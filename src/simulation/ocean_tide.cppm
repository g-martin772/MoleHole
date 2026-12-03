module;
#include <glm/glm.hpp>
export module MoleHole:Simulation.OceanTide;

import std;
import GPP;
import :Simulation.Components;
import :Simulation.Gravity;
import :Simulation.GeodesicBodies;
import :Simulation.TidalReadout;
import :Simulation.TidalTorque;
import :Physics.Tidal;

// Stage 5 of the tidal forces (docs/notes/tidal_forces.md §8): the equilibrium ocean tide. The sea surface of a body
// of radius R and surface gravity g is an equipotential of its own gravity and the tidal potential ½ E_ij xⁱ xʲ, so it
// lies h(n) = -(1 + k₂ - h₂) R² (n·E·n) / (2 g) above the radius (docs/notes/tidal_effects_references.md §5): a
// quadratic form n·T·n, highest along the stretch axis, traceless (the mean level does not move). E is the tensor the
// body feels: a geodesic body's own (relativistic), otherwise the field of every black hole and every other mass, as for
// the torque (§6). A tidally locked body is turned to face what pulls on it, rocking about that direction; the bulge
// follows the field, not the planet, so it sweeps across the surface: the hourly waves of Miller's planet, as Thorne
// explains them.
export namespace MoleHole
{
    [[nodiscard]] inline Matrix3 OuterSum(const TidalSample& sample)
    {
        Matrix3 tensor{};
        for (std::size_t k = 0; k < 3; ++k)
        {
            const auto& a = sample.AxesWorld[k];
            for (int i = 0; i < 3; ++i)
            {
                for (int j = 0; j < 3; ++j) tensor[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] += sample.EigenvaluesS2[k] * a[i] * a[j];
            }
        }
        return tensor;
    }

    // The tidal tensor a body feels (s⁻², world axes); nullopt for a geodesic body that is not in free fall
    [[nodiscard]] inline std::optional<Matrix3> BodyTidalTensorWorld(const GPP::Scene& scene, const entt::entity entity)
    {
        const auto& registry = scene.Registry();
        if (registry.all_of<GeodesicBodyComponent>(entity))
        {
            const auto sample = BodyTidalSample(scene, entity);
            if (!sample) return std::nullopt;
            return OuterSum(*sample);
        }
        std::vector<GravitySource> masses;
        for (auto [other, body, transform] : registry.view<const GPP::RigidBodyComponent, const GPP::TransformComponent>().each())
        {
            if (other == entity || body.Type != GPP::RigidBodyType::Dynamic || registry.all_of<GeodesicBodyComponent>(other)) continue;
            masses.push_back({transform.Position, body.Mass});
        }
        for (auto [other, body, transform] : registry.view<const NBodyComponent, const GPP::TransformComponent>().each())
        {
            if (other == entity || !(body.GM > 0.0)) continue;
            masses.push_back({transform.Position, body.GM / GPP::Units::kGravitationalConstant});
        }
        glm::dvec3 velocity(0.0);
        if (const auto* nbody = registry.try_get<const NBodyComponent>(entity)) velocity = nbody->Velocity;
        else if (const auto* v = registry.try_get<const GPP::VelocityComponent>(entity)) velocity = v->Linear;
        return RigidBodyTidalTensor(scene, masses, registry.get<const GPP::TransformComponent>(entity).Position, velocity);
    }

    // T (m) of the equilibrium tide: h(n) = n·T·n = -love R² (n·E·n) / (2 g)
    [[nodiscard]] inline Matrix3 EquilibriumTide(const Matrix3& tidal, const double radiusM, const double gravityMs2, const double love = 1.0)
    {
        Matrix3 tide{};
        const double scale = -love * radiusM * radiusM / (2.0 * gravityMs2);
        for (std::size_t i = 0; i < 3; ++i)
        {
            for (std::size_t j = 0; j < 3; ++j) tide[i][j] = scale * tidal[i][j];
        }
        return tide;
    }

    [[nodiscard]] inline double SeaLevel(const Matrix3& tide, const glm::dvec3& n)
    {
        double h = 0.0;
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j) h += n[i] * tide[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] * n[j];
        }
        return h;
    }

    // Directions spread evenly over the sphere (Fibonacci lattice), for averages over the surface
    [[nodiscard]] inline const std::vector<glm::dvec3>& SphereSamples()
    {
        static const std::vector<glm::dvec3> samples = []
        {
            constexpr int kCount = 4096;
            std::vector<glm::dvec3> out;
            out.reserve(kCount);
            const double golden = std::numbers::pi * (3.0 - std::sqrt(5.0));
            for (int i = 0; i < kCount; ++i)
            {
                const double y = 1.0 - 2.0 * (i + 0.5) / kCount;
                const double ring = std::sqrt(1.0 - y * y);
                out.emplace_back(ring * std::cos(golden * i), y, ring * std::sin(golden * i));
            }
            return out;
        }();
        return samples;
    }

    // An ocean world (flat floor `depthM` below the radius) holds a fixed volume of water. The tide only shapes the
    // equipotential; its level c is set so that the mean water column max(0, h + c + D) is D again. 0 for a deep
    // ocean (the tide is traceless, its mean is 0); for a shallow one the water gathers under the bulges and leaves
    // dry floor between them. `wetFraction`: the share of the surface under water.
    [[nodiscard]] inline double OceanLevelOffset(const Matrix3& tide, const double depthM, double& wetFraction)
    {
        const auto& samples = SphereSamples();
        std::vector<double> heights;
        heights.reserve(samples.size());
        for (const auto& n : samples) heights.push_back(SeaLevel(tide, n));
        const auto [lowest, highest] = std::ranges::minmax(heights);
        const auto column = [&](const double c)
        {
            double sum = 0.0;
            for (const double h : heights) sum += std::max(h + c + depthM, 0.0);
            return sum / static_cast<double>(heights.size());
        };
        double lo = -depthM - highest;
        double hi = -lowest;
        // Nowhere dry: the traceless tide leaves the mean level where it was
        if (lowest + depthM >= 0.0)
        {
            wetFraction = 1.0;
            return 0.0;
        }
        for (int i = 0; i < 100 && hi - lo > 1e-9 * std::max(1.0, std::abs(hi)); ++i)
        {
            const double mid = 0.5 * (lo + hi);
            if (column(mid) < depthM) lo = mid;
            else hi = mid;
        }
        const double c = 0.5 * (lo + hi);
        std::size_t wet = 0;
        for (const double h : heights) wet += h + c + depthM > 0.0 ? 1 : 0;
        wetFraction = static_cast<double>(wet) / static_cast<double>(heights.size());
        return c;
    }

    [[nodiscard]] inline std::array<double, 6> PackTide(const Matrix3& t) { return {t[0][0], t[1][1], t[2][2], t[0][1], t[0][2], t[1][2]}; }

    [[nodiscard]] inline Matrix3 UnpackTide(const std::array<double, 6>& p)
    {
        return {Vector3{p[0], p[3], p[4]}, Vector3{p[3], p[1], p[5]}, Vector3{p[4], p[5], p[2]}};
    }

    [[nodiscard]] inline glm::dvec3 RotateByQuaternion(const glm::vec4& q, const glm::dvec3& v)
    {
        const glm::dvec3 u(q.x, q.y, q.z);
        const double w = q.w;
        const glm::dvec3 t = 2.0 * glm::cross(u, v);
        return v + w * t + glm::cross(u, t);
    }

    // BodyOrientation of src/rendering/bodies.cppm (which builds on this partition), as a quaternion (x, y, z, w):
    // +Y turned onto the spin axis the shortest way, after a turn by `angle` about +Y. Tested to agree.
    [[nodiscard]] inline glm::vec4 SpinFrameQuaternion(const glm::vec3& spinAxis, const double angle)
    {
        glm::vec4 align{0.0f, 0.0f, 0.0f, 1.0f};
        const float length = glm::length(spinAxis);
        if (length > 0.0f)
        {
            const glm::vec3 to = spinAxis / length;
            if (to.y < -0.999999f) align = {1.0f, 0.0f, 0.0f, 0.0f};
            else align = glm::normalize(glm::vec4(to.z, 0.0f, -to.x, 1.0f + to.y));
        }
        const float half = static_cast<float>(0.5 * angle);
        const glm::vec4 spin{0.0f, std::sin(half), 0.0f, std::cos(half)};
        const glm::vec3 av(align), bv(spin);
        return glm::normalize(glm::vec4(align.w * bv + spin.w * av + glm::cross(av, bv), align.w * spin.w - glm::dot(av, bv)));
    }

    // The rotation angle (Surface::RotationAngle) that turns a body's longitude 0 towards the world direction `towards`:
    // its orientation is BodyOrientation(spin axis, angle + prime meridian), which takes body +X to
    // cos θ X₀ - sin θ Z₀ with X₀, Z₀ the images of +X and +Z at θ = 0
    [[nodiscard]] inline double LockedRotationAngle(const glm::vec3& spinAxis, const float primeMeridianDeg, const glm::dvec3& towards)
    {
        const glm::vec4 base = SpinFrameQuaternion(spinAxis, 0.0);
        const glm::dvec3 x0 = RotateByQuaternion(base, glm::dvec3(1.0, 0.0, 0.0));
        const glm::dvec3 z0 = RotateByQuaternion(base, glm::dvec3(0.0, 0.0, 1.0));
        const double theta = std::atan2(-glm::dot(towards, z0), glm::dot(towards, x0));
        return theta - static_cast<double>(primeMeridianDeg) * std::numbers::pi / 180.0;
    }

    // What a locked body faces: its geodesic body's hole, else the nearest black hole, else the stretch axis
    [[nodiscard]] inline glm::dvec3 TideLockDirection(const GPP::Scene& scene, const entt::entity entity, const Matrix3& tidal)
    {
        const auto& registry = scene.Registry();
        const glm::dvec3 position = registry.get<const GPP::TransformComponent>(entity).Position;
        if (const auto* geodesic = registry.try_get<const GeodesicBodyComponent>(entity))
        {
            if (const auto hole = FindHoleFrame(scene, geodesic->BlackHole)) return hole->Position - position;
        }
        double best = std::numeric_limits<double>::infinity();
        glm::dvec3 towards(0.0);
        for (auto [other, hole, transform] : registry.view<const BlackHoleComponent, const GPP::TransformComponent>().each())
        {
            const double distance = glm::distance(transform.Position, position);
            if (distance < best)
            {
                best = distance;
                towards = transform.Position - position;
            }
        }
        if (std::isfinite(best)) return towards;
        const auto axes = PrincipalAxes(tidal);
        return glm::dvec3(axes.Axes[0][0], axes.Axes[0][1], axes.Axes[0][2]);
    }

    // The tide of a body now: T (m, world axes, with the level offset of an ocean world in its diagonal) and its
    // range, and for a locked body the rotation angle that makes it face what pulls on it, rocking included.
    // The simulation keeps the readouts and the rotation with it; the renderer evaluates it afresh every frame, so a
    // still export (which runs no simulation) shows the tide too.
    // Equilibrium[n] = n·T₀·n is h_eq; the sea stands at SeaScale h_eq + Offset (Tide, offset in its diagonal), the solid
    // surface moves by BodyScale h_eq (Body).
    struct OceanTideState
    {
        Matrix3 Equilibrium{};
        Matrix3 Tide{};
        Matrix3 Body{};
        double SeaScale{1.0}, BodyScale{0.0};
        double Highest{0.0}, Lowest{0.0}, Offset{0.0}, WetFraction{1.0};
        double BodyHighest{0.0}, BodyLowest{0.0};
        bool Clamped{false};
        std::optional<double> LockedAngle; // Surface::RotationAngle, without the prime meridian
    };

    [[nodiscard]] inline std::optional<OceanTideState> EvaluateOceanTide(const GPP::Scene& scene, const entt::entity entity,
                                                                         const OceanTideComponent& tide, const SphereComponent& sphere)
    {
        const auto tidal = BodyTidalTensorWorld(scene, entity);
        if (!tidal || !(tide.SurfaceGravity > 0.0)) return std::nullopt;
        OceanTideState state;
        state.SeaScale = 1.0 + tide.LoveK;
        state.BodyScale = tide.LoveH;
        auto t = EquilibriumTide(*tidal, sphere.Radius, tide.SurfaceGravity);
        const auto axes = PrincipalAxes(t);
        double highest = axes.Eigenvalues[2];
        double lowest = axes.Eigenvalues[0];
        // The clamp applies to the largest of the sea and the body, keeping the shape
        const double largest = std::max(std::abs(highest), std::abs(lowest)) * std::max(state.SeaScale, state.BodyScale);
        state.Clamped = tide.MaxHeight > 0.0 && largest > tide.MaxHeight;
        if (state.Clamped)
        {
            const double scale = tide.MaxHeight / largest;
            for (auto& row : t)
            {
                for (auto& value : row) value *= scale;
            }
            highest *= scale;
            lowest *= scale;
        }
        state.Equilibrium = t;
        const auto scaled = [&](const double factor)
        {
            Matrix3 m = t;
            for (auto& row : m)
            {
                for (auto& value : row) value *= factor;
            }
            return m;
        };
        state.Body = scaled(state.BodyScale);
        state.BodyHighest = state.BodyScale * highest;
        state.BodyLowest = state.BodyScale * lowest;
        // An ocean world keeps its water: its column is the sea over the moving floor, (1 + k₂ - h₂) h_eq + c + D.
        // With a Terrain the land holds the ocean and the level stays put.
        double offset = 0.0;
        if (!scene.Registry().all_of<TerrainComponent>(entity))
            offset = OceanLevelOffset(scaled(state.SeaScale - state.BodyScale), tide.Depth, state.WetFraction);
        auto sea = scaled(state.SeaScale);
        for (std::size_t i = 0; i < 3; ++i) sea[i][i] += offset; // n·(T + c I)·n = n·T·n + c on the unit sphere
        state.Tide = sea;
        state.Offset = offset;
        state.Highest = state.SeaScale * highest + offset;
        state.Lowest = state.SeaScale * lowest + offset;

        const auto* surface = scene.Registry().try_get<const SurfaceComponent>(entity);
        if (tide.TidalLock && surface)
        {
            const auto towards = TideLockDirection(scene, entity, *tidal);
            if (glm::length(towards) > 0.0)
            {
                const double rocking = tide.LibrationPeriod > 0.0
                                           ? glm::radians(tide.LibrationAmplitude)
                                                 * std::sin(2.0 * std::numbers::pi * tide.LibrationTime / tide.LibrationPeriod)
                                           : 0.0;
                double angle = LockedRotationAngle(sphere.SpinAxis, surface->PrimeMeridian, glm::normalize(towards)) + rocking;
                angle = std::fmod(angle, 2.0 * std::numbers::pi);
                state.LockedAngle = angle < 0.0 ? angle + 2.0 * std::numbers::pi : angle;
            }
        }
        return state;
    }

    class OceanTideModule final : public GPP::ISimulationModule
    {
    public:
        // After the bodies have moved and turned (geodesics, rotation)
        [[nodiscard]] GPP::SimulationPhase Phase() const noexcept override { return GPP::SimulationPhase::PostSim; }
        [[nodiscard]] bool ReportsChanges() const noexcept override { return true; }

        void OnTick(GPP::Scene& scene, const float deltaTime) override
        {
            const double seconds = static_cast<double>(deltaTime) * scene.Metadata().TimeScale;
            auto& registry = scene.Registry();
            for (auto [entity, tide, sphere] : registry.view<OceanTideComponent, const SphereComponent>().each())
            {
                double rate = 1.0;
                const auto* geodesic = registry.try_get<const GeodesicBodyComponent>(entity);
                if (geodesic && geodesic->Status == GeodesicBodyStatus::FreeFall) rate = geodesic->ClockRate;
                tide.LibrationTime += seconds * rate;
                scene.MarkDirty(entity);
                if (!registry.all_of<GPP::TransformComponent>(entity)) continue;

                const auto state = EvaluateOceanTide(scene, entity, tide, sphere);
                if (!state)
                {
                    tide.Tide = {};
                    tide.BodyTide = {};
                    tide.BodyHighest = tide.BodyLowest = 0.0;
                    tide.Highest = tide.Lowest = tide.Offset = 0.0;
                    tide.WetFraction = 1.0;
                    tide.Clamped = false;
                    continue;
                }
                tide.Tide = PackTide(state->Tide);
                tide.BodyTide = PackTide(state->Body);
                tide.BodyHighest = state->BodyHighest;
                tide.BodyLowest = state->BodyLowest;
                tide.Highest = state->Highest;
                tide.Lowest = state->Lowest;
                tide.Offset = state->Offset;
                tide.WetFraction = state->WetFraction;
                tide.Clamped = state->Clamped;
                if (state->LockedAngle)
                {
                    if (auto* surface = registry.try_get<SurfaceComponent>(entity)) surface->RotationAngle = *state->LockedAngle;
                }
            }
        }
    };
}
