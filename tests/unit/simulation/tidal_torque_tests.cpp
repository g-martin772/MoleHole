#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

import GPP;
import MoleHole;
import glm;
import std;

using namespace GPP;
using namespace MoleHole;
using Catch::Approx;

// Stage 3a of the tidal forces: the gravity-gradient torque on rigid bodies (docs/notes/tidal_forces.md §6).
namespace
{
    constexpr double kGM = Units::kGravitationalConstant * Units::kSolarMass;

    glm::dmat3 RotationZ(const double angle)
    {
        const double c = std::cos(angle), s = std::sin(angle);
        return glm::dmat3(glm::dvec3(c, s, 0.0), glm::dvec3(-s, c, 0.0), glm::dvec3(0.0, 0.0, 1.0));
    }

    // Newtonian reference (docs/notes/tidal_effects_references.md §1): τ = 3GM/r³ r̂ × (I r̂), r̂ from the mass to the body
    glm::dvec3 NewtonianTorquePerMass(const glm::dvec3& rHat, const double r, const glm::dmat3& axes, const glm::dvec3& moments)
    {
        const glm::dmat3 inertia = axes * glm::dmat3(glm::dvec3(moments.x, 0, 0), glm::dvec3(0, moments.y, 0), glm::dvec3(0, 0, moments.z))
                                   * glm::transpose(axes);
        return 3.0 * kGM / (r * r * r) * glm::cross(rHat, inertia * rHat);
    }

    struct TidalScene
    {
        std::shared_ptr<EventDispatcher> Dispatcher = std::make_shared<EventDispatcher>();
        std::shared_ptr<Logger> Log = std::make_shared<Logger>();
        std::shared_ptr<PhysicsSimulationModule> Physics = std::make_shared<PhysicsSimulationModule>(Dispatcher, Log);
        GravitySimulationModule Gravity{Physics, Dispatcher, Log};
        Scene World{"Tidal torque"};
        entt::entity Body{};
    };

    // A 8 m x 2 m x 2 m box (long along its local x) at 10⁴ km from a solar-mass hole, its long axis turned 30° away
    // from the radial direction about z
    std::unique_ptr<TidalScene> MakeTiltedBox(const ColliderShape shape = ColliderShape::Box)
    {
        RegisterComponents();
        auto test = std::make_unique<TidalScene>();
        auto& registry = test->World.Registry();
        const auto hole = test->World.CreateEntity("Hole");
        registry.emplace<TransformComponent>(hole, TransformComponent{});
        registry.emplace<BlackHoleComponent>(hole, BlackHoleComponent{.Mass = Units::kSolarMass});
        test->Body = test->World.CreateEntity("Box");
        const float half = glm::radians(15.0f);
        registry.emplace<TransformComponent>(test->Body, TransformComponent{.Position = {1.0e7, 0.0, 0.0},
                                                                            .Rotation = glm::quat(std::cos(half), 0.0f, 0.0f, std::sin(half))});
        registry.emplace<RigidBodyComponent>(test->Body, RigidBodyComponent{.Type = RigidBodyType::Dynamic, .Mass = 1000.0,
                                                                            .AngularDamping = 0.0f, .EnableGravity = true});
        registry.emplace<ColliderComponent>(test->Body, ColliderComponent{.Shape = shape, .HalfExtents = {4.0, 1.0, 1.0}, .Radius = 2.0});
        return test;
    }

    // Angular velocity of the body after `ticks` steps of 1/60 s
    glm::dvec3 Spin(TidalScene& test, const int ticks)
    {
        test.Gravity.OnInit(test.World);
        test.Physics->OnInit(test.World);
        for (int i = 0; i < ticks; ++i)
        {
            test.Gravity.OnTick(test.World, 1.0f / 60.0f);
            test.Physics->OnTick(test.World, 1.0f / 60.0f);
        }
        auto* dynamic = test.Physics->FindActor(test.Body)->is<physx::PxRigidDynamic>();
        const auto w = dynamic->getAngularVelocity();
        test.Physics->OnShutdown(test.World);
        return {w.x, w.y, w.z};
    }
}

TEST_CASE("Tidal torque: Euler's form agrees with the Newtonian vector form", "[simulation][tidal][torque]")
{
    const double r = 1.0e7;
    const glm::dvec3 moments(0.7, 5.6, 4.1);
    for (const auto& rHat : {glm::dvec3(1.0, 0.0, 0.0), glm::normalize(glm::dvec3(0.3, -0.8, 0.5))})
    {
        for (const double angle : {0.0, 0.4, 1.9})
        {
            INFO("angle = " << angle);
            const auto axes = RotationZ(angle) * glm::dmat3(glm::dvec3(1, 0, 0), glm::dvec3(0, std::cos(0.7), std::sin(0.7)),
                                                            glm::dvec3(0, -std::sin(0.7), std::cos(0.7)));
            const std::array<GravitySource, 1> mass{GravitySource{.PositionM = -rHat * r, .MassKg = Units::kSolarMass}};
            const auto tidal = NewtonianTidalTensor(mass, glm::dvec3(0.0));
            const glm::dvec3 angular = GravityGradientAngularAcceleration(tidal, axes, moments);
            // α = I⁻¹ τ, so I α must be the reference torque
            const glm::dmat3 inertia = axes * glm::dmat3(glm::dvec3(moments.x, 0, 0), glm::dvec3(0, moments.y, 0), glm::dvec3(0, 0, moments.z))
                                       * glm::transpose(axes);
            const glm::dvec3 torque = inertia * angular;
            const glm::dvec3 expected = NewtonianTorquePerMass(rHat, r, axes, moments);
            const double scale = 3.0 * kGM / (r * r * r) * 5.0;
            for (int i = 0; i < 3; ++i) CHECK(torque[i] == Approx(expected[i]).margin(1e-12 * scale));
        }
    }
    // Isotropic bodies and bodies aligned with the field feel none
    const std::array<GravitySource, 1> mass{GravitySource{.PositionM = {-r, 0.0, 0.0}, .MassKg = Units::kSolarMass}};
    const auto tidal = NewtonianTidalTensor(mass, glm::dvec3(0.0));
    CHECK(glm::length(GravityGradientAngularAcceleration(tidal, RotationZ(0.3), glm::dvec3(2.0))) == Approx(0.0).margin(1e-18));
    CHECK(glm::length(GravityGradientAngularAcceleration(tidal, glm::dmat3(1.0), moments)) == Approx(0.0).margin(1e-18));
    CHECK(glm::length(GravityGradientAngularAcceleration(tidal, RotationZ(0.3), glm::dvec3(0.0, 1.0, 1.0))) == 0.0);
}

TEST_CASE("Tidal torque: the tidal tensors of masses and holes", "[simulation][tidal][torque]")
{
    const double r = 1.0e7;
    const std::array<GravitySource, 1> mass{GravitySource{.PositionM = {0.0, 0.0, 0.0}, .MassKg = Units::kSolarMass}};
    const auto newtonian = NewtonianTidalTensor(mass, glm::dvec3(r, 0.0, 0.0));
    const double unit = kGM / (r * r * r);
    CHECK(newtonian[0][0] == Approx(-2.0 * unit));
    CHECK(newtonian[1][1] == Approx(unit));
    CHECK(newtonian[2][2] == Approx(unit));
    CHECK(newtonian[0][0] + newtonian[1][1] + newtonian[2][2] == Approx(0.0).margin(1e-12 * unit));
    CHECK(NewtonianTidalTensor(mass, glm::dvec3(r, 0.0, 0.0), 0.5)[0][0] == Approx(-unit));

    // Far from a hole the relativistic tensor of a slow observer is the Newtonian one
    RegisterComponents();
    Scene scene("Hole");
    const auto hole = scene.CreateEntity("Hole");
    scene.Registry().emplace<TransformComponent>(hole, TransformComponent{});
    scene.Registry().emplace<BlackHoleComponent>(hole, BlackHoleComponent{.Mass = Units::kSolarMass});
    const auto relativistic = RigidBodyTidalTensor(scene, {}, glm::dvec3(r, 0.0, 0.0), glm::dvec3(0.0));
    for (std::size_t i = 0; i < 3; ++i)
    {
        for (std::size_t j = 0; j < 3; ++j) CHECK(relativistic[i][j] == Approx(newtonian[i][j]).margin(1e-3 * unit));
    }
    // Inside the horizon there is none
    const auto inside = RigidBodyTidalTensor(scene, {}, glm::dvec3(1000.0, 0.0, 0.0), glm::dvec3(0.0));
    CHECK(inside[0][0] == 0.0);
}

TEST_CASE("Tidal torque: a tilted box swings back towards the radial direction", "[simulation][tidal][torque]")
{
    // α_z = 3GM/r³ (I_long - I_short) cos 30° sin 30° / I_short, with I/m = (b² + c²)/3 of the box: restoring (< 0)
    const double r = 1.0e7;
    const double longMoment = (1.0 + 1.0) / 3.0;
    const double shortMoment = (16.0 + 1.0) / 3.0;
    const double expected = 3.0 * kGM / (r * r * r) * (longMoment - shortMoment) * std::cos(glm::radians(30.0))
                            * std::sin(glm::radians(30.0)) / shortMoment;
    REQUIRE(expected < 0.0);

    auto box = MakeTiltedBox();
    const auto spin = Spin(*box, 30);
    // 0.5 s of an almost constant angular acceleration (the box barely turns or falls in that time)
    CHECK(spin.z == Approx(expected * 0.5).epsilon(0.03));
    CHECK(std::abs(spin.x) < 1e-3 * std::abs(spin.z));
    CHECK(std::abs(spin.y) < 1e-3 * std::abs(spin.z));

    // Exaggerated twice by its Tidal Response. Not exactly twice the spin: the doubled box turns twice as far
    // (about 0.02 rad in 0.5 s) towards alignment, where the torque (∝ sin 2θ) is about 1 % weaker
    auto doubled = MakeTiltedBox();
    doubled->World.Registry().emplace<TidalResponseComponent>(doubled->Body, TidalResponseComponent{.Scale = 2.0});
    CHECK(Spin(*doubled, 30).z == Approx(2.0 * spin.z).epsilon(0.01));

    // Switched off, or a sphere: no spin at all
    auto off = MakeTiltedBox();
    off->World.Registry().emplace<TidalResponseComponent>(off->Body, TidalResponseComponent{.Torque = false});
    CHECK(glm::length(Spin(*off, 30)) == 0.0);
    auto ball = MakeTiltedBox(ColliderShape::Sphere);
    CHECK(glm::length(Spin(*ball, 30)) == 0.0);

    // No gravity, no tidal torque
    auto weightless = MakeTiltedBox();
    weightless->Gravity.SetGravityMultiplier(0.0f);
    CHECK(glm::length(Spin(*weightless, 30)) == 0.0);
}
