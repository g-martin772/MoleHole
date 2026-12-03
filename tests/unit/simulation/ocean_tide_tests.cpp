#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

import GPP;
import MoleHole;
import glm;
import std;

using namespace GPP;
using namespace MoleHole;
using Catch::Approx;

// Stage 5 of the tidal forces: the equilibrium ocean tide (docs/notes/tidal_forces.md §8).
namespace
{
    constexpr double kEarthRadius = 6.371e6;
    constexpr double kEarthGM = 3.986004418e14;
    constexpr double kMoonGM = Units::kGravitationalConstant * 7.342e22;
    constexpr double kMoonDistance = 3.844e8;

    // The Earth (an N-body body with an ocean tide) and the Moon on its +x axis
    Scene MakeEarthMoon(const OceanTideComponent& tide)
    {
        RegisterComponents();
        Scene scene("Earth and Moon");
        auto& registry = scene.Registry();
        const auto earth = scene.CreateEntity("Earth");
        registry.emplace<TransformComponent>(earth, TransformComponent{});
        registry.emplace<SphereComponent>(earth, SphereComponent{.Radius = kEarthRadius});
        registry.emplace<NBodyComponent>(earth, NBodyComponent{.GM = kEarthGM});
        registry.emplace<OceanTideComponent>(earth, tide);
        const auto moon = scene.CreateEntity("Moon");
        registry.emplace<TransformComponent>(moon, TransformComponent{.Position = {kMoonDistance, 0.0, 0.0}});
        registry.emplace<NBodyComponent>(moon, NBodyComponent{.GM = kMoonGM});
        return scene;
    }

    OceanTideComponent& TideOf(Scene& scene, const std::string& name)
    {
        for (auto [entity, tide, metadata] : scene.Registry().view<OceanTideComponent, const MetadataComponent>().each())
        {
            if (metadata.Name == name) return tide;
        }
        throw std::runtime_error("no tide");
    }

    // The tide of a planet the size of the Earth on Miller's orbit around a 10⁹ M☉ near-extremal hole
    Scene MakeMiller(const OceanTideComponent& tide)
    {
        RegisterComponents();
        Scene scene("Miller");
        auto& registry = scene.Registry();
        const auto hole = scene.CreateEntity("Gargantua");
        registry.emplace<TransformComponent>(hole, TransformComponent{});
        registry.emplace<BlackHoleComponent>(hole, BlackHoleComponent{.Mass = 1.0e9 * Units::kSolarMass,
                                                                       .SpinRange = BlackHoleSpinRange::NearExtremal,
                                                                       .SpinGap = 1.3e-14});
        const auto planet = scene.CreateEntity("Miller");
        registry.emplace<TransformComponent>(planet, TransformComponent{.Position = {0.0, 0.0, 2.08837e12}});
        registry.emplace<SphereComponent>(planet, SphereComponent{.Radius = kEarthRadius});
        registry.emplace<SurfaceComponent>(planet, SurfaceComponent{});
        registry.emplace<GeodesicBodyComponent>(planet, GeodesicBodyComponent{.Launch = GeodesicLaunch::Orbiting});
        registry.emplace<OceanTideComponent>(planet, tide);
        return scene;
    }
}

TEST_CASE("Ocean tide: the Moon's equilibrium tide on the Earth", "[simulation][tidal][tide]")
{
    // (m_Moon / M_Earth) R⁴ / d³ at the sub-Moon point, half of it below at 90° (tidal_effects_references.md §5)
    const double peak = kMoonGM / kEarthGM * std::pow(kEarthRadius, 4) / std::pow(kMoonDistance, 3);
    CHECK(peak == Approx(0.357).epsilon(0.01));

    const OceanTideComponent deep{.SurfaceGravity = kEarthGM / (kEarthRadius * kEarthRadius)};
    auto scene = MakeEarthMoon(deep);
    OceanTideModule module;
    module.OnTick(scene, 0.0f);
    auto& tide = TideOf(scene, "Earth");
    CHECK(tide.Highest == Approx(peak).epsilon(1e-6));
    CHECK(tide.Lowest == Approx(-0.5 * peak).epsilon(1e-6));
    CHECK(tide.Offset == 0.0); // a 4 km ocean covers it all
    CHECK(tide.WetFraction == 1.0);
    const auto t = UnpackTide(tide.Tide);
    CHECK(SeaLevel(t, glm::dvec3(1.0, 0.0, 0.0)) == Approx(peak).epsilon(1e-6));  // towards the Moon
    CHECK(SeaLevel(t, glm::dvec3(-1.0, 0.0, 0.0)) == Approx(peak).epsilon(1e-6)); // and away from it
    CHECK(SeaLevel(t, glm::dvec3(0.0, 1.0, 0.0)) == Approx(-0.5 * peak).epsilon(1e-6));
    // Mean sea level unchanged: the tide is traceless
    CHECK(t[0][0] + t[1][1] + t[2][2] == Approx(0.0).margin(1e-12));

    // An elastic Earth (h₂ = 0.6, k₂ = 0.3): the sea stands at 1.3 h_eq, the sea floor moves by 0.6 h_eq, so the tide
    // relative to the floor is (1 + k₂ - h₂) = 0.7 of the rigid one
    auto elastic = MakeEarthMoon({.SurfaceGravity = deep.SurfaceGravity, .LoveH = 0.6, .LoveK = 0.3});
    module.OnTick(elastic, 0.0f);
    const auto& earth = TideOf(elastic, "Earth");
    CHECK(earth.Highest == Approx(1.3 * peak).epsilon(1e-6));
    CHECK(earth.BodyHighest == Approx(0.6 * peak).epsilon(1e-6));
    CHECK(earth.BodyLowest == Approx(-0.3 * peak).epsilon(1e-6));
    const glm::dvec3 subMoon(1.0, 0.0, 0.0);
    CHECK(SeaLevel(UnpackTide(earth.Tide), subMoon) - SeaLevel(UnpackTide(earth.BodyTide), subMoon) == Approx(0.7 * peak).epsilon(1e-6));
    CHECK(TideOf(scene, "Earth").BodyHighest == 0.0); // rigid by default
    auto clamped = MakeEarthMoon({.SurfaceGravity = deep.SurfaceGravity, .MaxHeight = 0.1});
    module.OnTick(clamped, 0.0f);
    CHECK(TideOf(clamped, "Earth").Clamped);
    CHECK(TideOf(clamped, "Earth").Highest == Approx(0.1));
    CHECK(TideOf(clamped, "Earth").Lowest == Approx(-0.05));
}

TEST_CASE("Ocean tide: an ocean world keeps its water", "[simulation][tidal][tide]")
{
    // A tide of +0.36 / -0.18 m on an ocean only 5 cm deep: the water gathers under the two bulges
    auto scene = MakeEarthMoon({.SurfaceGravity = kEarthGM / (kEarthRadius * kEarthRadius), .Depth = 0.05});
    OceanTideModule module;
    module.OnTick(scene, 0.0f);
    const auto& tide = TideOf(scene, "Earth");
    CHECK(tide.WetFraction < 0.6);
    CHECK(tide.WetFraction > 0.0);
    const auto t = UnpackTide(tide.Tide);
    double column = 0.0;
    for (const auto& n : SphereSamples()) column += std::max(SeaLevel(t, n) + 0.05, 0.0);
    CHECK(column / static_cast<double>(SphereSamples().size()) == Approx(0.05).epsilon(1e-6));
    // The bulges are wet, the ring between them is dry
    CHECK(SeaLevel(t, glm::dvec3(1.0, 0.0, 0.0)) > -0.05);
    CHECK(SeaLevel(t, glm::dvec3(0.0, 0.0, 1.0)) < -0.05);
}

TEST_CASE("Ocean tide: a tidally locked planet faces the hole and rocks", "[simulation][tidal][tide]")
{
    const glm::vec3 axis = glm::normalize(glm::vec3(0.2f, 1.0f, -0.1f));
    for (const glm::dvec3 towards : {glm::dvec3(0.3, 0.1, 0.9), glm::dvec3(-0.7, 0.0, -0.2)})
    {
        const double angle = LockedRotationAngle(axis, 30.0f, glm::normalize(towards));
        const glm::vec4 q = BodyOrientation(axis, angle + glm::radians(30.0));
        const glm::dvec3 facing = RotateByQuaternion(q, glm::dvec3(1.0, 0.0, 0.0));
        // Longitude 0 faces the target, up to the target's tilt out of the equatorial plane
        const glm::dvec3 flat = glm::normalize(towards - glm::dot(towards, glm::dvec3(axis)) * glm::dvec3(axis));
        CHECK(glm::dot(facing, flat) == Approx(1.0).epsilon(1e-6));
    }
}

TEST_CASE("Ocean tide: Miller's planet and the rocking that makes its waves", "[simulation][tidal][tide][validation]")
{
    // Stretch -3/M², squeezes 1/M² (along the orbit) and 2/M² (out of its plane) for the orbiting frame
    // (tidal_forces.md §3); GM/c³ = 4925.5 s at 10⁹ M☉, R = 6371 km, g = 12.75 m/s² (interstellar_planets.md §2)
    const double unit = 1.0 / std::pow(Units::kGravitationalConstant * 1.0e9 * Units::kSolarMass / std::pow(Units::kSpeedOfLight, 3), 2);
    const double scale = kEarthRadius * kEarthRadius / (2.0 * 12.75);
    const double highest = 3.0 * unit * scale;
    const double alongOrbit = -1.0 * unit * scale;
    CHECK(highest == Approx(196.8e3).epsilon(1e-3));

    const OceanTideComponent tideSettings{.SurfaceGravity = 12.75, .Depth = 200.0e3, .TidalLock = true};

    auto scene = MakeMiller(tideSettings);
    GeodesicSimulationModule geodesics;
    OceanTideModule module;
    geodesics.OnTick(scene, 0.0f);
    module.OnTick(scene, 0.0f);
    const auto& tide = TideOf(scene, "Miller");
    // (-3, 1, 2) / M² is the r → M limit; at r - M = 4e-5 M the eigenvalues differ by a few 1e-4
    CHECK(tide.Highest == Approx(highest).epsilon(1e-3));
    CHECK(tide.Lowest == Approx(-2.0 * unit * scale).epsilon(1e-3));
    CHECK(tide.WetFraction == 1.0);

    // Locked: the planet's longitude 0 faces Gargantua, under the bulge
    const auto& registry = scene.Registry();
    entt::entity planet{};
    for (auto [entity, component] : registry.view<const OceanTideComponent>().each()) planet = entity;
    const auto& surface = registry.get<const SurfaceComponent>(planet);
    const auto& sphere = registry.get<const SphereComponent>(planet);
    const glm::vec4 q = BodyOrientation(sphere.SpinAxis, surface.RotationAngle + glm::radians(surface.PrimeMeridian));
    const glm::dvec3 facing = RotateByQuaternion(q, glm::dvec3(1.0, 0.0, 0.0));
    const glm::dvec3 towards = -glm::normalize(registry.get<const TransformComponent>(planet).Position);
    CHECK(glm::dot(facing, towards) == Approx(1.0).epsilon(1e-6));
    const auto t = UnpackTide(tide.Tide);
    CHECK(SeaLevel(t, facing) == Approx(highest).epsilon(1e-3));

    // Rocking by δ about the spin axis moves the bulge across a point 45° from it by (H_radial - H_orbit) sin 2ψ δ:
    // 0.218° gives the film's ±1 km
    const double delta = glm::radians(0.2183);
    const glm::dvec3 spin(sphere.SpinAxis);
    const auto turned = [&](const double by) { return glm::dvec3(glm::rotate(glm::dmat4(1.0), by, spin) * glm::dvec4(facing, 0.0)); };
    const glm::dvec3 point = turned(glm::radians(45.0));
    const auto levelAfterRocking = [&](const double by) { return SeaLevel(t, glm::dvec3(glm::rotate(glm::dmat4(1.0), -by, spin) * glm::dvec4(point, 0.0))); };
    CHECK((highest - alongOrbit) * delta == Approx(1000.0).epsilon(1e-3));
    CHECK(0.5 * (levelAfterRocking(delta) - levelAfterRocking(-delta)) == Approx(1000.0).epsilon(1e-3));
}

TEST_CASE("Ocean tide: its spin frame is the renderer's body orientation", "[simulation][tidal][tide]")
{
    for (const glm::vec3 axis : {glm::vec3(0.0f, 1.0f, 0.0f), glm::normalize(glm::vec3(0.4f, 0.8f, -0.3f)), glm::vec3(0.0f, -1.0f, 0.0f)})
    {
        for (const double angle : {0.0, 1.1, -2.5})
        {
            const glm::vec4 a = SpinFrameQuaternion(axis, angle);
            const glm::vec4 b = BodyOrientation(axis, angle);
            CHECK(std::abs(glm::dot(a, b)) == Approx(1.0f).epsilon(1e-6));
        }
    }
}

TEST_CASE("Ocean tide: a fluid ocean world bulges itself and keeps its water", "[simulation][tidal][tide]")
{
    // Homogeneous fluid body: h₂ = 5/2, k₂ = 3/2. The floor moves by 2.5 h_eq, the sea by 2.5 h_eq + c: the ocean's
    // column 1 + k₂ - h₂ = 0 varies not at all, so a shallow ocean covers it all and c stays 0
    auto scene = MakeEarthMoon({.SurfaceGravity = kEarthGM / (kEarthRadius * kEarthRadius), .LoveH = 2.5, .LoveK = 1.5, .Depth = 0.05});
    OceanTideModule module;
    module.OnTick(scene, 0.0f);
    const auto& tide = TideOf(scene, "Earth");
    const double peak = kMoonGM / kEarthGM * std::pow(kEarthRadius, 4) / std::pow(kMoonDistance, 3);
    CHECK(tide.BodyHighest == Approx(2.5 * peak).epsilon(1e-6));
    CHECK(tide.WetFraction == 1.0);
    CHECK(tide.Offset == Approx(0.0).margin(1e-9));
}
