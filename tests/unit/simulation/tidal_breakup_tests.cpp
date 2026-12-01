#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

import GPP;
import MoleHole;
import glm;
import std;

using namespace GPP;
using namespace MoleHole;
using Catch::Approx;

// Stage 4 of the tidal forces: the Roche check and break-up (docs/notes/tidal_forces.md §7).
namespace
{
    constexpr double kGM = Units::kGravitationalConstant * Units::kSolarMass;
    constexpr double kDensity = 5500.0; // rocky, kg/m³
    constexpr double kRadius = 1.0e5;   // m

    // Rigid Roche distance from a solar-mass hole for the rocky body: 2GM/d³ = (4π/3) G ρ
    double RigidRocheDistance()
    {
        return std::cbrt(2.0 * kGM / (kRocheRigidFactor * Units::kGravitationalConstant * kDensity));
    }

    struct BreakupScene
    {
        std::shared_ptr<EventDispatcher> Dispatcher = std::make_shared<EventDispatcher>();
        std::shared_ptr<Logger> Log = std::make_shared<Logger>();
        std::shared_ptr<PhysicsSimulationModule> Physics = std::make_shared<PhysicsSimulationModule>(Dispatcher, Log);
        std::shared_ptr<GravitySimulationModule> Gravity = std::make_shared<GravitySimulationModule>(Physics, Dispatcher, Log);
        GeodesicSimulationModule Geodesics{Log};
        TidalBreakupModule Breakup{Physics, Gravity, Log};
        Scene World{"Roche"};
        std::uint64_t Body = 0;
    };

    std::unique_ptr<BreakupScene> MakeScene(const double distance, const bool geodesic)
    {
        RegisterComponents();
        auto test = std::make_unique<BreakupScene>();
        auto& registry = test->World.Registry();
        const auto hole = test->World.CreateEntity("Hole");
        registry.emplace<TransformComponent>(hole, TransformComponent{});
        registry.emplace<BlackHoleComponent>(hole, BlackHoleComponent{.Mass = Units::kSolarMass});

        const auto body = test->World.CreateEntity("Moon");
        test->Body = test->World.GuidOf(body);
        registry.emplace<TransformComponent>(body, TransformComponent{.Position = {distance, 0.0, 0.0}});
        registry.emplace<SphereComponent>(body, SphereComponent{.Radius = kRadius, .Color = {0.6f, 0.6f, 0.6f}});
        if (geodesic)
        {
            registry.emplace<GeodesicBodyComponent>(body, GeodesicBodyComponent{.Launch = GeodesicLaunch::Orbiting});
            registry.emplace<TidalResponseComponent>(body, TidalResponseComponent{.Density = kDensity, .Breakup = true});
        }
        else
        {
            const double mass = kDensity * 4.0 / 3.0 * std::numbers::pi * kRadius * kRadius * kRadius;
            registry.emplace<RigidBodyComponent>(body, RigidBodyComponent{.Type = RigidBodyType::Dynamic, .Mass = mass, .EnableGravity = true});
            registry.emplace<ColliderComponent>(body, ColliderComponent{.Shape = ColliderShape::Sphere, .Radius = kRadius});
            registry.emplace<VelocityComponent>(body, VelocityComponent{.Linear = {0.0, 0.0, 1000.0}});
            // Density from the mass and the sphere's volume
            registry.emplace<TidalResponseComponent>(body, TidalResponseComponent{.Breakup = true});
        }
        test->Gravity->OnInit(test->World);
        test->Physics->OnInit(test->World);
        test->Geodesics.OnInit(test->World);
        return test;
    }

    void Tick(BreakupScene& test, const int ticks = 1)
    {
        for (int i = 0; i < ticks; ++i)
        {
            constexpr float dt = 1.0f / 60.0f;
            test.Gravity->OnTick(test.World, dt);
            test.Physics->OnTick(test.World, dt);
            test.Geodesics.OnTick(test.World, dt);
            test.Breakup.OnTick(test.World, dt);
        }
    }

    std::vector<entt::entity> Fragments(const BreakupScene& test)
    {
        std::vector<entt::entity> out;
        for (auto [entity, response] : test.World.Registry().view<const TidalResponseComponent>().each())
        {
            if (test.World.GuidOf(entity) != test.Body) out.push_back(entity);
        }
        return out;
    }
}

TEST_CASE("Roche: the criterion reproduces the classical Roche distances", "[simulation][tidal][roche]")
{
    // λ_crit = k G ρ against λ = 2GM/d³ of a primary of density ρ_M and radius R_M: d = (2 (4π/3) / k)^⅓ R_M (ρ_M/ρ)^⅓
    CHECK(std::cbrt(2.0 * (4.0 * std::numbers::pi / 3.0) / kRocheRigidFactor) == Approx(1.26).epsilon(1e-3));
    CHECK(std::cbrt(2.0 * (4.0 * std::numbers::pi / 3.0) / kRocheFluidFactor) == Approx(2.455).epsilon(1e-3));

    TidalResponseComponent rigid;
    CHECK(CriticalTidalStretch(rigid, 1000.0) == Approx(4.18879 * Units::kGravitationalConstant * 1000.0));
    TidalResponseComponent fluid{.Cohesion = TidalCohesion::Fluid};
    CHECK(CriticalTidalStretch(fluid, 1000.0) == Approx(0.5661 * Units::kGravitationalConstant * 1000.0).epsilon(1e-3));
    TidalResponseComponent custom{.Cohesion = TidalCohesion::Custom, .CriticalFactor = 2.0};
    CHECK(CriticalTidalStretch(custom, 1000.0) == Approx(2.0 * Units::kGravitationalConstant * 1000.0));

    // Fragments fill the body without reaching past it, and have stable, distinct guids
    const auto offsets = FragmentOffsets(3.0, 2, glm::dvec3(0.0, 0.0, 1.0));
    REQUIRE(offsets.size() == 8);
    for (const auto& offset : offsets) CHECK(glm::length(offset) + 1.5 <= 3.0 * std::sqrt(3.0) / 2.0 + 1.5 + 1e-12);
    for (const auto& offset : offsets) CHECK(std::abs(offset.z) == Approx(1.5));
    CHECK(FragmentOffsets(3.0, 3, glm::dvec3(1.0, 0.0, 0.0)).size() == 27);
    std::set<std::uint64_t> guids;
    for (int i = 0; i < 64; ++i) guids.insert(FragmentGuid(42, i));
    CHECK(guids.size() == 64);
    CHECK(FragmentGuid(42, 3) == FragmentGuid(42, 3));
}

TEST_CASE("Roche: a rigid body breaks up inside its Roche distance and not outside", "[simulation][tidal][roche]")
{
    const double limit = RigidRocheDistance();

    auto outside = MakeScene(1.1 * limit, false);
    Tick(*outside);
    const auto body = outside->World.FindByGuid(outside->Body);
    REQUIRE(outside->World.IsValid(body));
    // λ ∝ 1/d³: stress (d_crit / d)³; the hole's relativistic tensor is Newtonian this far out (3.7e5 r_g)
    CHECK(outside->World.Registry().get<TidalResponseComponent>(body).Stress == Approx(1.0 / (1.1 * 1.1 * 1.1)).epsilon(1e-3));
    CHECK(Fragments(*outside).empty());

    auto inside = MakeScene(0.9 * limit, false);
    const double mass = inside->World.Registry().get<RigidBodyComponent>(inside->World.FindByGuid(inside->Body)).Mass;
    Tick(*inside);
    CHECK_FALSE(inside->World.IsValid(inside->World.FindByGuid(inside->Body)));
    const auto fragments = Fragments(*inside);
    REQUIRE(fragments.size() == 8);
    double total = 0.0;
    glm::dvec3 centre(0.0);
    for (const auto fragment : fragments)
    {
        const auto& registry = inside->World.Registry();
        total += registry.get<RigidBodyComponent>(fragment).Mass;
        centre += registry.get<TransformComponent>(fragment).Position;
        CHECK(registry.get<SphereComponent>(fragment).Radius == Approx(kRadius / 2.0));
        CHECK(registry.get<ColliderComponent>(fragment).Radius == Approx(kRadius / 2.0));
        CHECK_FALSE(registry.get<TidalResponseComponent>(fragment).Breakup);
        CHECK(registry.get<TidalResponseComponent>(fragment).Density == Approx(kDensity));
        // The body's velocity (it was not spinning)
        CHECK(registry.get<VelocityComponent>(fragment).Linear.z == Approx(1000.0).epsilon(1e-3));
    }
    CHECK(total == Approx(mass));
    // Centred where the body was
    CHECK((centre / 8.0).x == Approx(0.9 * limit).epsilon(1e-6));

    // The debris is checked but never breaks again, though each fragment is past the limit too
    Tick(*inside, 3);
    CHECK(Fragments(*inside).size() == 8);
    for (const auto fragment : Fragments(*inside)) CHECK(inside->World.Registry().get<TidalResponseComponent>(fragment).Stress > 1.0);
}

TEST_CASE("Roche: a geodesic body's debris spreads in orbital energy across the body", "[simulation][tidal][roche]")
{
    const double limit = RigidRocheDistance();
    auto test = MakeScene(0.9 * limit, true);
    Tick(*test);
    REQUIRE_FALSE(test->World.IsValid(test->World.FindByGuid(test->Body)));
    Tick(*test); // the fragments launch
    const auto fragments = Fragments(*test);
    REQUIRE(fragments.size() == 8);

    double lowest = std::numeric_limits<double>::infinity();
    double highest = -lowest;
    for (const auto fragment : fragments)
    {
        const auto& body = test->World.Registry().get<GeodesicBodyComponent>(fragment);
        REQUIRE(body.Status == GeodesicBodyStatus::FreeFall);
        CHECK(body.Launch == GeodesicLaunch::Velocity);
        lowest = std::min(lowest, body.State.Energy);
        highest = std::max(highest, body.State.Energy);
    }
    // Frozen in: the same local velocity at depths R apart along the (radial) stretch axis gives ΔE = (M / r²) R in
    // units of c² (docs/notes/tidal_effects_references.md §4), lengths in M
    const double rg = kGM / (Units::kSpeedOfLight * Units::kSpeedOfLight);
    const double r = 0.9 * limit / rg;
    const double spread = (kRadius / rg) / (r * r);
    CHECK(highest - lowest == Approx(spread).epsilon(0.02));
}
