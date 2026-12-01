module;
#include <glm/glm.hpp>
export module MoleHole:Simulation.TidalBreakup;

import std;
import GPP;
import :Simulation.Components;
import :Simulation.Gravity;
import :Simulation.GeodesicBodies;
import :Simulation.TidalReadout;
import :Simulation.TidalTorque;
import :Physics.Observer;
import :Physics.Tidal;

// Stage 4 of the tidal forces (docs/notes/tidal_forces.md §7): the Roche check and break-up. A body survives tides
// while its strongest tidal stretch λ (s⁻², from the tidal tensor it feels) stays below λ_crit = k G ρ, with k = 4π/3
// for a rigid body (tidal pull at the surface = surface gravity) and 0.566 for a synchronously rotating fluid one
// (docs/notes/tidal_effects_references.md §3). Past it, a body with Breakup falls apart into k³ fragments packed in a
// cube aligned with the stretch axis. Every fragment starts with the body's velocity at its own place (the frozen-in
// approximation): the spread in orbital energy of the debris, ΔE ≈ (GM/r²) R across the body, follows from where the
// fragments sit (§4 there). Fragments are debris: they are checked, but never break again.
export namespace MoleHole
{
    constexpr double kRocheRigidFactor = 4.0 * std::numbers::pi / 3.0;
    // 2 × 0.0901 π: Chandrasekhar's synchronous Roche ellipsoid, Ω² / (π G ρ) = 0.0901 with λ = 2 Ω² on a circular orbit
    constexpr double kRocheFluidFactor = 2.0 * 0.0901 * std::numbers::pi;

    [[nodiscard]] inline double RocheFactor(const TidalResponseComponent& response)
    {
        switch (response.Cohesion)
        {
        case TidalCohesion::Rigid: return kRocheRigidFactor;
        case TidalCohesion::Fluid: return kRocheFluidFactor;
        case TidalCohesion::Custom: return std::max(response.CriticalFactor, 0.0);
        }
        return kRocheRigidFactor;
    }

    // The strongest stretch a body of density ρ (kg/m³) survives, s⁻²
    [[nodiscard]] inline double CriticalTidalStretch(const TidalResponseComponent& response, const double densityKgM3)
    {
        return RocheFactor(response) * GPP::Units::kGravitationalConstant * densityKgM3;
    }

    // The radius of the sphere a body is treated as: its Sphere, else the sphere of its collider's volume; 0 when unknown
    [[nodiscard]] inline double BodyRadius(const GPP::Scene& scene, const entt::entity entity)
    {
        const auto& registry = scene.Registry();
        if (const auto* sphere = registry.try_get<const SphereComponent>(entity); sphere && sphere->Radius > 0.0) return sphere->Radius;
        if (const auto* collider = registry.try_get<const GPP::ColliderComponent>(entity))
        {
            const double pi = std::numbers::pi;
            switch (collider->Shape)
            {
            case GPP::ColliderShape::Sphere: return collider->Radius;
            case GPP::ColliderShape::Box:
                return std::cbrt(3.0 / (4.0 * pi) * 8.0 * collider->HalfExtents.x * collider->HalfExtents.y * collider->HalfExtents.z);
            case GPP::ColliderShape::Capsule:
                return std::cbrt(3.0 / (4.0 * pi)
                                 * (pi * collider->Radius * collider->Radius * 2.0 * collider->HalfHeight
                                    + 4.0 / 3.0 * pi * collider->Radius * collider->Radius * collider->Radius));
            default: return 0.0;
            }
        }
        return 0.0;
    }

    // The body's density: the component's, or its RigidBody's mass over the volume of BodyRadius; 0 when unknown
    [[nodiscard]] inline double BodyDensity(const GPP::Scene& scene, const entt::entity entity, const TidalResponseComponent& response)
    {
        if (response.Density > 0.0) return response.Density;
        const auto* body = scene.Registry().try_get<const GPP::RigidBodyComponent>(entity);
        const double radius = BodyRadius(scene, entity);
        if (!body || !(radius > 0.0) || !(body->Mass > 0.0)) return 0.0;
        return body->Mass / (4.0 / 3.0 * std::numbers::pi * radius * radius * radius);
    }

    // The tidal state of a body: the strongest stretch (s⁻², >= 0) and its axis in the world
    struct TidalStretch
    {
        double Stretch{0.0};
        glm::dvec3 Axis{1.0, 0.0, 0.0};
    };

    [[nodiscard]] inline TidalStretch StrongestStretch(const Matrix3& tidalWorld)
    {
        const auto axes = PrincipalAxes(tidalWorld);
        return {std::max(-axes.Eigenvalues[0], 0.0), glm::dvec3(axes.Axes[0][0], axes.Axes[0][1], axes.Axes[0][2])};
    }

    // Offsets of the k³ fragments from the centre, in a cube of edge 2R aligned with `axis`; each fragment is a sphere
    // of radius R / k, so neighbours touch and none reaches beyond the body
    [[nodiscard]] inline std::vector<glm::dvec3> FragmentOffsets(const double radius, const int perAxis, const glm::dvec3& axis)
    {
        const glm::dvec3 a = glm::normalize(axis);
        const glm::dvec3 helper = std::abs(a.y) < 0.9 ? glm::dvec3(0.0, 1.0, 0.0) : glm::dvec3(1.0, 0.0, 0.0);
        const glm::dvec3 b = glm::normalize(glm::cross(a, helper));
        const glm::dvec3 c = glm::cross(a, b);
        std::vector<glm::dvec3> offsets;
        const double step = 2.0 * radius / perAxis;
        const auto coordinate = [&](const int i) { return -radius + step * (i + 0.5); };
        for (int i = 0; i < perAxis; ++i)
        {
            for (int j = 0; j < perAxis; ++j)
            {
                for (int k = 0; k < perAxis; ++k) offsets.push_back(coordinate(i) * a + coordinate(j) * b + coordinate(k) * c);
            }
        }
        return offsets;
    }

    // Guid of fragment `index` of the body with `guid`: deterministic, so replays break up the same way
    [[nodiscard]] inline std::uint64_t FragmentGuid(const std::uint64_t guid, const int index)
    {
        std::uint64_t h = guid ^ (0x9E3779B97F4A7C15ull * static_cast<std::uint64_t>(index + 1));
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33;
        return h == 0 ? 1 : h;
    }

    class TidalBreakupModule final : public GPP::ISimulationModule
    {
    public:
        TidalBreakupModule(std::shared_ptr<GPP::PhysicsSimulationModule> physics, std::shared_ptr<GravitySimulationModule> gravity,
                           std::shared_ptr<GPP::Logger> logger = nullptr)
            : m_Physics(std::move(physics)), m_Gravity(std::move(gravity)), m_Logger(std::move(logger))
        {
        }

        // After the bodies have moved this tick (PhysX and the geodesics)
        [[nodiscard]] GPP::SimulationPhase Phase() const noexcept override { return GPP::SimulationPhase::PostSim; }
        [[nodiscard]] bool ReportsChanges() const noexcept override { return true; }

        void OnTick(GPP::Scene& scene, float) override
        {
            auto& registry = scene.Registry();
            const double multiplier = m_Gravity ? m_Gravity->GetGravityMultiplier() : 1.0;

            // The masses of the gravity module other than the black holes
            std::vector<GravitySource> masses;
            for (auto [entity, body, transform] : registry.view<const GPP::RigidBodyComponent, const GPP::TransformComponent>().each())
            {
                if (body.Type != GPP::RigidBodyType::Dynamic || registry.all_of<GeodesicBodyComponent>(entity)) continue;
                masses.push_back({transform.Position, body.Mass});
            }

            std::vector<std::pair<entt::entity, glm::dvec3>> breaking;
            for (auto [entity, response, transform] : registry.view<TidalResponseComponent, const GPP::TransformComponent>().each())
            {
                const double previous = response.Stress;
                response.Stress = 0.0;
                const double density = BodyDensity(scene, entity, response);
                const double critical = CriticalTidalStretch(response, density);
                std::optional<TidalStretch> stretch;
                if (const auto* geodesic = registry.try_get<const GeodesicBodyComponent>(entity))
                {
                    if (const auto sample = BodyTidalSample(scene, entity))
                        stretch = TidalStretch{std::max(-sample->EigenvaluesS2[0], 0.0), sample->AxesWorld[0]};
                    static_cast<void>(geodesic);
                }
                else if (const auto* body = registry.try_get<const GPP::RigidBodyComponent>(entity);
                         body && body->Type == GPP::RigidBodyType::Dynamic && body->EnableGravity)
                {
                    const glm::dvec3 velocity = LinearVelocity(scene, entity);
                    stretch = StrongestStretch(RigidBodyTidalTensor(scene, masses, transform.Position, velocity,
                                                                    multiplier * body->GravityScale));
                }
                if (stretch && critical > 0.0) response.Stress = stretch->Stretch / critical;
                if (response.Stress != previous) scene.MarkDirty(entity);
                if (response.Breakup && response.Stress >= 1.0) breaking.emplace_back(entity, stretch->Axis);
            }
            for (const auto& [entity, axis] : breaking) BreakUp(scene, entity, axis);
        }

    private:
        [[nodiscard]] glm::dvec3 LinearVelocity(const GPP::Scene& scene, const entt::entity entity) const
        {
            if (m_Physics)
            {
                if (auto* actor = m_Physics->FindActor(entity))
                {
                    if (auto* dynamic = actor->is<physx::PxRigidDynamic>())
                    {
                        const auto v = dynamic->getLinearVelocity();
                        return {v.x, v.y, v.z};
                    }
                }
            }
            if (const auto* velocity = scene.Registry().try_get<const GPP::VelocityComponent>(entity)) return velocity->Linear;
            return glm::dvec3(0.0);
        }

        [[nodiscard]] glm::dvec3 AngularVelocity(const GPP::Scene& scene, const entt::entity entity) const
        {
            if (m_Physics)
            {
                if (auto* actor = m_Physics->FindActor(entity))
                {
                    if (auto* dynamic = actor->is<physx::PxRigidDynamic>())
                    {
                        const auto w = dynamic->getAngularVelocity();
                        return {w.x, w.y, w.z};
                    }
                }
            }
            if (const auto* velocity = scene.Registry().try_get<const GPP::VelocityComponent>(entity)) return velocity->Angular;
            return glm::dvec3(0.0);
        }

        void BreakUp(GPP::Scene& scene, const entt::entity entity, const glm::dvec3& axis)
        {
            auto& registry = scene.Registry();
            if (!scene.IsValid(entity)) return;
            const auto& response = registry.get<const TidalResponseComponent>(entity);
            const double radius = BodyRadius(scene, entity);
            if (!(radius > 0.0)) return;
            const int perAxis = std::clamp(response.FragmentsPerAxis, 2, 4);
            const auto offsets = FragmentOffsets(radius, perAxis, axis);
            const double fragmentRadius = radius / perAxis;
            const auto count = static_cast<double>(offsets.size());

            const auto transform = registry.get<const GPP::TransformComponent>(entity);
            const std::uint64_t guid = scene.GuidOf(entity);
            const auto* metadata = registry.try_get<const GPP::MetadataComponent>(entity);
            const std::string name = metadata && !metadata->Name.empty() ? metadata->Name : std::string("Body");
            const auto* sphere = registry.try_get<const SphereComponent>(entity);
            const auto* surface = registry.try_get<const SurfaceComponent>(entity);
            const auto* rigid = registry.try_get<const GPP::RigidBodyComponent>(entity);
            const auto* collider = registry.try_get<const GPP::ColliderComponent>(entity);
            const auto* geodesic = registry.try_get<const GeodesicBodyComponent>(entity);

            // A geodesic body's fragments launch with its velocity relative to the local ZAMO
            std::optional<glm::dvec3> zamoVelocity;
            if (geodesic && geodesic->Status == GeodesicBodyStatus::FreeFall)
            {
                if (const auto hole = FindHoleFrame(scene, geodesic->BlackHole))
                {
                    const auto v = ZamoVelocity(hole->Metric, geodesic->State);
                    zamoVelocity = glm::dvec3(v[0], v[1], v[2]);
                }
            }
            const glm::dvec3 linear = LinearVelocity(scene, entity);
            const glm::dvec3 angular = AngularVelocity(scene, entity);

            auto debris = response;
            debris.Breakup = false;
            debris.Stress = 0.0;
            if (debris.Density <= 0.0) debris.Density = BodyDensity(scene, entity, response);

            struct Fragment
            {
                std::uint64_t Guid;
                std::string Name;
                glm::dvec3 Position;
                glm::dvec3 Velocity;
            };
            std::vector<Fragment> fragments;
            for (std::size_t i = 0; i < offsets.size(); ++i)
            {
                fragments.push_back({FragmentGuid(guid, static_cast<int>(i)), std::format("{} fragment {}", name, i + 1),
                                     transform.Position + offsets[i], linear + glm::cross(angular, offsets[i])});
            }
            // Copies of what the fragments inherit, before the body (and the component pointers) go away
            const std::optional<SphereComponent> sphereCopy = sphere ? std::optional(*sphere) : std::nullopt;
            const std::optional<SurfaceComponent> surfaceCopy = surface ? std::optional(*surface) : std::nullopt;
            const std::optional<GPP::RigidBodyComponent> rigidCopy = rigid ? std::optional(*rigid) : std::nullopt;
            const std::optional<GPP::ColliderComponent> colliderCopy = collider ? std::optional(*collider) : std::nullopt;
            const std::optional<GeodesicBodyComponent> geodesicCopy = geodesic ? std::optional(*geodesic) : std::nullopt;
            const double stress = response.Stress;

            scene.DestroyEntity(entity);
            for (const auto& fragment : fragments)
            {
                if (scene.IsValid(scene.FindByGuid(fragment.Guid))) continue;
                const auto created = scene.CreateEntityWithGuid(fragment.Guid, fragment.Name, "Sphere");
                registry.emplace<GPP::TransformComponent>(created, GPP::TransformComponent{.Position = fragment.Position,
                                                                                         .Rotation = transform.Rotation,
                                                                                         .Scale = transform.Scale});
                SphereComponent fragmentSphere = sphereCopy.value_or(SphereComponent{});
                fragmentSphere.Radius = fragmentRadius;
                registry.emplace<SphereComponent>(created, fragmentSphere);
                if (surfaceCopy) registry.emplace<SurfaceComponent>(created, *surfaceCopy);
                registry.emplace<TidalResponseComponent>(created, debris);
                if (geodesicCopy)
                {
                    GeodesicBodyComponent body;
                    body.BlackHole = geodesicCopy->BlackHole;
                    if (zamoVelocity)
                    {
                        body.Launch = GeodesicLaunch::Velocity;
                        body.LaunchVelocity = *zamoVelocity;
                    }
                    else
                    {
                        body.Launch = geodesicCopy->Launch;
                        body.Retrograde = geodesicCopy->Retrograde;
                        body.LaunchVelocity = geodesicCopy->LaunchVelocity;
                    }
                    registry.emplace<GeodesicBodyComponent>(created, body);
                }
                else if (rigidCopy)
                {
                    auto body = *rigidCopy;
                    body.Mass = rigidCopy->Mass / count;
                    registry.emplace<GPP::RigidBodyComponent>(created, body);
                    GPP::ColliderComponent shape = colliderCopy.value_or(GPP::ColliderComponent{});
                    shape.Shape = GPP::ColliderShape::Sphere;
                    shape.Radius = fragmentRadius;
                    registry.emplace<GPP::ColliderComponent>(created, shape);
                    registry.emplace<GPP::VelocityComponent>(created, GPP::VelocityComponent{.Linear = fragment.Velocity,
                                                                                         .Angular = angular});
                }
                scene.MarkDirty(created);
            }
            if (m_Logger)
            {
                m_Logger->Info("TidalBreakup: '{}' crossed its Roche limit (stress {:.2f}) and broke into {} fragments", name,
                               stress, fragments.size());
            }
        }

        std::shared_ptr<GPP::PhysicsSimulationModule> m_Physics;
        std::shared_ptr<GravitySimulationModule> m_Gravity;
        std::shared_ptr<GPP::Logger> m_Logger;
    };
}
