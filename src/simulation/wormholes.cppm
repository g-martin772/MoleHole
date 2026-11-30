module;
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
export module MoleHole:Simulation.Wormholes;

import std;
import GPP;
import :Simulation.Components;
import :Physics.Wormhole;

// Wormhole mouths in the scene: their frames, the pairing, the universe a point belongs to and what happens to
// something that moves through a throat. The renderer (shaders/wormhole.glsl, FillWormholeData) and the camera use the
// same maps. Background: docs/notes/wormhole.md
export namespace MoleHole
{
    constexpr int kMaxWormholeMouths = 4;

    struct MouthView
    {
        std::uint64_t Guid{0};
        glm::dvec3 Center{0.0}; // m
        glm::dmat3 Frame{1.0};  // columns: the mouth's local axes in the world (its Transform rotation)
        WormholeParams Shape;   // m
        double EllRadius{0.0};  // ℓ_R: the proper distance at the edge of the lensing region
        double Radius{0.0};     // R = WormholeIntegrationRadius
        int Pair{-1};           // index of the paired mouth in the same list, -1 when unpaired
        std::string Sky;
        std::string FarSky;
    };

    // Visible mouths in a fixed order (by guid), at most kMaxWormholeMouths. A mouth is paired only when its Exit is
    // another listed mouth.
    [[nodiscard]] inline std::vector<MouthView> CollectMouths(const GPP::Scene& scene)
    {
        std::vector<MouthView> mouths;
        for (auto [entity, mouth, transform] : scene.Registry().view<const WormholeComponent, const GPP::TransformComponent>().each())
        {
            if (IsHidden(scene, entity)) continue;
            MouthView view;
            view.Guid = scene.GuidOf(entity);
            view.Center = transform.Position;
            view.Frame = glm::dmat3(glm::mat3_cast(glm::normalize(transform.Rotation)));
            view.Shape = WormholeShapeOf(mouth);
            if (!(view.Shape.ThroatRadius > 0.0)) continue;
            view.Radius = WormholeIntegrationRadius(view.Shape);
            view.EllRadius = WormholeEllOfRadius(view.Shape, view.Radius);
            view.Sky = mouth.Sky;
            view.FarSky = mouth.FarSky;
            view.Pair = -1;
            mouths.push_back(std::move(view));
        }
        std::ranges::sort(mouths, {}, &MouthView::Guid);
        if (mouths.size() > static_cast<std::size_t>(kMaxWormholeMouths)) mouths.resize(kMaxWormholeMouths);
        for (auto& mouth : mouths)
        {
            const auto entity = scene.FindByGuid(mouth.Guid);
            const auto exit = scene.Registry().get<const WormholeComponent>(entity).Exit;
            for (std::size_t j = 0; j < mouths.size(); ++j)
            {
                if (mouths[j].Guid == exit && exit != mouth.Guid) mouth.Pair = static_cast<int>(j);
            }
        }
        return mouths;
    }

    [[nodiscard]] inline WormholeVector ToArray(const glm::dvec3& v) { return {v.x, v.y, v.z}; }
    [[nodiscard]] inline glm::dvec3 ToVec(const WormholeVector& v) { return {v[0], v[1], v[2]}; }

    // The nearest mouth to a world point (by distance to its centre), -1 without mouths.
    [[nodiscard]] inline int NearestMouth(const std::vector<MouthView>& mouths, const glm::dvec3& point)
    {
        int best = -1;
        double bestDistance = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < mouths.size(); ++i)
        {
            const double distance = glm::distance(point, mouths[i].Center);
            if (distance < bestDistance)
            {
                bestDistance = distance;
                best = static_cast<int>(i);
            }
        }
        return best;
    }

    // Sky of the universe a world point is in: the Sky of the nearest mouth, the default sky ("") without mouths.
    [[nodiscard]] inline std::string UniverseSky(const std::vector<MouthView>& mouths, const glm::dvec3& point)
    {
        const int nearest = NearestMouth(mouths, point);
        return nearest < 0 ? std::string() : mouths[static_cast<std::size_t>(nearest)].Sky;
    }

    // The one extra sky the tracer can show (binding 4): the first non-empty Sky or FarSky of the mouths. Mouths asking
    // for a different one get the default sky (WormholeSkyWarning says so).
    [[nodiscard]] inline std::string WormholeSecondSky(const std::vector<MouthView>& mouths)
    {
        for (const auto& mouth : mouths)
        {
            if (!mouth.Sky.empty()) return mouth.Sky;
            if (!mouth.FarSky.empty()) return mouth.FarSky;
        }
        return {};
    }

    [[nodiscard]] inline std::optional<std::string> WormholeSkyWarning(const std::vector<MouthView>& mouths)
    {
        const auto second = WormholeSecondSky(mouths);
        for (const auto& mouth : mouths)
        {
            for (const auto* sky : {&mouth.Sky, &mouth.FarSky})
            {
                if (!sky->empty() && *sky != second)
                    return std::format("Wormhole skies: only '{}' is shown besides the default sky, not '{}'", second, *sky);
            }
        }
        return std::nullopt;
    }

    // A position and orientation in the world that has passed through a throat.
    struct ThroatCrossing
    {
        glm::dvec3 Position{0.0};
        glm::dvec3 Front{0.0, 0.0, -1.0};
        glm::dvec3 Up{0.0, 1.0, 0.0};
        glm::dvec3 Velocity{0.0};
        int From{-1};
        int To{-1};
    };

    // Moves the world point `localPoint` (in mouth `from`'s frame, at or inside its throat sphere) and the vectors at
    // it to the paired mouth: depth d below the throat sphere becomes height d above the other one.
    [[nodiscard]] inline ThroatCrossing CrossToPair(const std::vector<MouthView>& mouths, const int from, const glm::dvec3& localPoint,
                                                    const glm::dvec3& front, const glm::dvec3& up, const glm::dvec3& velocity)
    {
        const auto& a = mouths[static_cast<std::size_t>(from)];
        const auto& b = mouths[static_cast<std::size_t>(a.Pair)];
        const double distance = glm::length(localPoint);
        const glm::dvec3 n = distance > 0.0 ? localPoint / distance : glm::dvec3(1.0, 0.0, 0.0);
        const double throat = a.Shape.ThroatRadius;
        const glm::dvec3 exitLocal = ToVec(CrossThroatDirection(ToArray(n))) * (2.0 * throat - std::min(distance, throat));
        const auto carry = [&](const glm::dvec3& world)
        {
            const glm::dvec3 local = glm::transpose(a.Frame) * world;
            return b.Frame * ToVec(CrossThroatVector(ToArray(local), ToArray(n)));
        };
        return ThroatCrossing{.Position = b.Center + b.Frame * exitLocal, .Front = carry(front), .Up = carry(up),
                              .Velocity = carry(velocity), .From = from, .To = a.Pair};
    }

    // Movement from `previous` to `next` (world, m) that enters the throat sphere (radius ρ) of a mouth: continued on
    // the other side of a paired mouth, stopped at the throat of an unpaired one (there is nowhere to go). nullopt when
    // no throat is reached.
    [[nodiscard]] inline std::optional<ThroatCrossing> CrossWormholes(const std::vector<MouthView>& mouths, const glm::dvec3& previous,
                                                                      const glm::dvec3& next, const glm::dvec3& front,
                                                                      const glm::dvec3& up, const glm::dvec3& velocity = glm::dvec3(0.0))
    {
        const glm::dvec3 step = next - previous;
        const double length = glm::length(step);
        int hit = -1;
        double hitT = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < mouths.size(); ++i)
        {
            const auto& mouth = mouths[i];
            const double throat = mouth.Shape.ThroatRadius;
            const glm::dvec3 rel = previous - mouth.Center;
            if (glm::dot(rel, rel) < throat * throat)
            {
                // Already inside (placed there): push it through at once
                hit = static_cast<int>(i);
                hitT = 0.0;
                break;
            }
            if (!(length > 0.0)) continue;
            const glm::dvec3 dir = step / length;
            const double b = glm::dot(rel, dir);
            const double disc = b * b - (glm::dot(rel, rel) - throat * throat);
            if (disc < 0.0) continue;
            const double t = -b - std::sqrt(disc);
            if (t >= 0.0 && t <= length && t < hitT)
            {
                hit = static_cast<int>(i);
                hitT = t;
            }
        }
        if (hit < 0) return std::nullopt;

        const auto& mouth = mouths[static_cast<std::size_t>(hit)];
        const glm::dvec3 dir = length > 0.0 ? step / length : glm::dvec3(0.0);
        const glm::dvec3 entry = previous + dir * hitT;
        if (mouth.Pair < 0)
        {
            const glm::dvec3 rel = entry - mouth.Center;
            const double distance = glm::length(rel);
            const glm::dvec3 n = distance > 0.0 ? rel / distance : glm::dvec3(1.0, 0.0, 0.0);
            return ThroatCrossing{.Position = mouth.Center + n * mouth.Shape.ThroatRadius * (1.0 + 1e-9), .Front = front,
                                  .Up = up, .Velocity = glm::dvec3(0.0), .From = hit, .To = -1};
        }
        // On the throat, then the rest of the step continues inwards, which is outwards on the other side
        const glm::dvec3 local = glm::transpose(mouth.Frame) * (entry - mouth.Center);
        auto crossing = CrossToPair(mouths, hit, local, front, up, velocity);
        const double rest = hitT == 0.0 ? 0.0 : length - hitT;
        if (rest > 0.0)
        {
            const glm::dvec3 restWorld = dir * rest;
            const glm::dvec3 restLocal = glm::transpose(mouth.Frame) * restWorld;
            const double distance = glm::length(local);
            const glm::dvec3 n = distance > 0.0 ? local / distance : glm::dvec3(1.0, 0.0, 0.0);
            crossing.Position += mouths[static_cast<std::size_t>(mouth.Pair)].Frame * ToVec(CrossThroatVector(ToArray(restLocal), ToArray(n)));
        }
        return crossing;
    }

    // Yaw and pitch (degrees) of the free-fly camera (src/rendering/camera.cppm) looking along `front`.
    [[nodiscard]] inline std::pair<float, float> YawPitchOf(const glm::dvec3& front)
    {
        const glm::dvec3 f = glm::normalize(front);
        return {static_cast<float>(glm::degrees(std::atan2(f.z, f.x))),
                static_cast<float>(glm::degrees(std::asin(std::clamp(f.y, -1.0, 1.0))))};
    }
}
