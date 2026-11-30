module;
#include <glm/glm.hpp>
export module MoleHole:Simulation.TidalTorque;

import std;
import GPP;
import :Simulation.Components;
import :Simulation.Gravity;
import :Simulation.GeodesicBodies;
import :Simulation.TidalReadout;
import :Rendering.Metric;
import :Physics.Observer;
import :Physics.Tidal;

// Stage 3a of the tidal forces (docs/notes/tidal_forces.md §6): the gravity-gradient torque on rigid bodies.
// A body with density ρ in the tidal field E_ij (s⁻²) feels τ_i = -ε_ijk E_jl I_lk about its centre of mass
// (docs/notes/tidal_effects_references.md §1). In the body's principal frame that is Euler's form
//   τ_x = E_yz (I_y - I_z),  τ_y = E_zx (I_z - I_x),  τ_z = E_xy (I_x - I_y),
// which vanishes for a sphere and turns a body's axis of smallest moment towards the stretch axis. Black holes
// contribute their relativistic tidal tensor for an observer moving with the body; every other mass the Newtonian
// GM/d³ (δ - 3 d̂ d̂ᵀ). The torque is handed to PhysX as an angular acceleration, which depends only on the mass
// distribution: moments of planet-sized bodies overflow PhysX's floats.
export namespace MoleHole
{
    // Σ GM/d³ (δ_ij - 3 d̂_i d̂_j) over point masses, d̂ from each mass to `positionM`; s⁻². Masses closer than 1 mm
    // (the body itself) are skipped, as in NewtonianAcceleration.
    [[nodiscard]] inline Matrix3 NewtonianTidalTensor(std::span<const GravitySource> sources, const glm::dvec3& positionM,
                                                      const double multiplier = 1.0)
    {
        Matrix3 tensor{};
        for (const auto& source : sources)
        {
            const glm::dvec3 d = positionM - source.PositionM;
            const double distance2 = glm::dot(d, d);
            if (!(distance2 > 1e-6)) continue;
            const double distance = std::sqrt(distance2);
            const double strength = multiplier * GPP::Units::kGravitationalConstant * source.MassKg / (distance2 * distance);
            const glm::dvec3 n = d / distance;
            for (int i = 0; i < 3; ++i)
            {
                for (int j = 0; j < 3; ++j)
                {
                    tensor[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] +=
                        strength * ((i == j ? 1.0 : 0.0) - 3.0 * n[i] * n[j]);
                }
            }
        }
        return tensor;
    }

    // A black hole's tidal tensor in world axes (s⁻²) for an observer at `positionM` moving with `velocityMs` through
    // the world, taken as its velocity relative to the local ZAMO (they differ by the frame dragging, which is small
    // where rigid bodies fly). nullopt inside the horizon.
    [[nodiscard]] inline std::optional<Matrix3> HoleTidalTensorWorld(const HoleFrame& hole, const glm::dvec3& positionM,
                                                                     const glm::dvec3& velocityMs)
    {
        const glm::dvec3 bl = WorldToBoyerLindquist(hole, positionM);
        if (!(bl.x > OuterHorizonRadius(hole.Metric))) return std::nullopt;
        const auto basis = BoyerLindquistBasisWorld(hole, bl);
        Vector3 velocity{glm::dot(velocityMs, basis[0]) / GPP::Units::kSpeedOfLight,
                         glm::dot(velocityMs, basis[1]) / GPP::Units::kSpeedOfLight,
                         glm::dot(velocityMs, basis[2]) / GPP::Units::kSpeedOfLight};
        const double speed = std::sqrt(Dot3(velocity, velocity));
        if (speed >= 0.999)
        {
            for (auto& v : velocity) v *= 0.999 / speed;
        }
        const auto sample = MakeTidalSample(hole, bl, velocity);
        Matrix3 tensor{};
        for (std::size_t k = 0; k < 3; ++k)
        {
            const auto& a = sample.AxesWorld[k];
            for (int i = 0; i < 3; ++i)
            {
                for (int j = 0; j < 3; ++j)
                {
                    tensor[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] += sample.EigenvaluesS2[k] * a[i] * a[j];
                }
            }
        }
        return tensor;
    }

    // Angular acceleration (rad/s², world) of a rigid body in the tidal field `tidalWorld` (s⁻², world axes): its
    // principal axes are the columns of `principalAxes` (world), its principal moments per unit mass `momentsPerMass`
    // (m²). Zero for equal moments. Non-finite or non-positive moments give zero.
    [[nodiscard]] inline glm::dvec3 GravityGradientAngularAcceleration(const Matrix3& tidalWorld, const glm::dmat3& principalAxes,
                                                                       const glm::dvec3& momentsPerMass)
    {
        const glm::dvec3& i = momentsPerMass;
        if (!(i.x > 0.0 && i.y > 0.0 && i.z > 0.0) || !std::isfinite(i.x + i.y + i.z)) return glm::dvec3(0.0);
        // E in the body frame: E_b = Rᵀ E R
        const auto component = [&](const int a, const int b)
        {
            double sum = 0.0;
            for (int m = 0; m < 3; ++m)
            {
                for (int n = 0; n < 3; ++n)
                {
                    sum += principalAxes[a][m] * tidalWorld[static_cast<std::size_t>(m)][static_cast<std::size_t>(n)] * principalAxes[b][n];
                }
            }
            return sum;
        };
        const glm::dvec3 torquePerMass(component(1, 2) * (i.y - i.z), component(2, 0) * (i.z - i.x), component(0, 1) * (i.x - i.y));
        return principalAxes * (torquePerMass / i);
    }

    // The tidal tensor a rigid body at `positionM` moving with `velocityMs` feels (s⁻², world): every black hole's
    // relativistic one plus the Newtonian one of the other masses. `sources` must not contain the black holes.
    [[nodiscard]] inline Matrix3 RigidBodyTidalTensor(const GPP::Scene& scene, std::span<const GravitySource> sources,
                                                      const glm::dvec3& positionM, const glm::dvec3& velocityMs,
                                                      const double multiplier = 1.0)
    {
        auto tensor = NewtonianTidalTensor(sources, positionM, multiplier);
        for (const auto entity : scene.Registry().view<const BlackHoleComponent, const GPP::TransformComponent>())
        {
            const auto frame = FindHoleFrame(scene, scene.GuidOf(entity));
            if (!frame) continue;
            if (const auto holeTensor = HoleTidalTensorWorld(*frame, positionM, velocityMs))
            {
                for (std::size_t i = 0; i < 3; ++i)
                {
                    for (std::size_t j = 0; j < 3; ++j) tensor[i][j] += multiplier * (*holeTensor)[i][j];
                }
            }
        }
        return tensor;
    }
}
