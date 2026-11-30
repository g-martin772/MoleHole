#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

import GPP;
import MoleHole;
import glm;
import std;

using namespace GPP;
using namespace MoleHole;
using Catch::Approx;

// The Dneg wormhole of Interstellar (James, von Tunzelmann, Franklin & Thorne, Am. J. Phys. 83, 486 (2015)): metric,
// embedding, geodesics through the throat, the world map around a mouth and what crosses the throat.
namespace
{
    // The film's wormhole in units of its throat radius: 2a = 0.01 ρ, W = 0.05 ρ (the paper, Sec. VI)
    WormholeParams Film(const double throat = 1.0)
    {
        return MakeWormholeParams(throat, 0.01 * throat, 0.05 * throat);
    }

    // Δφ of a light ray with impact parameter B between ℓ = from and ℓ = to (no turning point in between), by Simpson's
    // rule on dφ/dℓ = (B / r²) / √(1 - B² / r²): the independent reference for the integrator
    double SweptAngle(const WormholeParams& p, const double b, const double from, const double to, const int panels = 20000)
    {
        const auto rate = [&](const double ell)
        {
            const double r = WormholeRadius(p, ell).R;
            return b / (r * r) / std::sqrt(1.0 - b * b / (r * r));
        };
        const double h = (to - from) / panels;
        double sum = rate(from) + rate(to);
        for (int i = 1; i < panels; ++i) sum += rate(from + h * i) * (i % 2 ? 4.0 : 2.0);
        return std::abs(sum * h / 3.0);
    }

    // Δφ from ℓ = start in to the turning point ℓ_t (r(ℓ_t) = B) and out to ℓ = end; ℓ = ℓ_t + u² removes the
    // square-root singularity at the turning point
    double SweptAngleWithTurn(const WormholeParams& p, const double b, const double start, const double end)
    {
        const double turn = WormholeEllOfRadius(p, b);
        const auto leg = [&](const double outer)
        {
            const double top = std::sqrt(outer - turn);
            constexpr int kPanels = 20000;
            const double h = top / kPanels;
            const auto rate = [&](const double u)
            {
                if (u == 0.0)
                {
                    // limit: 2u (B/r²) / √(1 - B²/r²) → 2 (B / r²) / √(2 r' / r) at the turning point
                    const auto shape = WormholeRadius(p, turn);
                    return 2.0 * b / (shape.R * shape.R) / std::sqrt(2.0 * shape.DR / shape.R);
                }
                const double ell = turn + u * u;
                const double r = WormholeRadius(p, ell).R;
                return 2.0 * u * b / (r * r) / std::sqrt(1.0 - b * b / (r * r));
            };
            double sum = rate(0.0) + rate(top);
            for (int i = 1; i < kPanels; ++i) sum += rate(h * i) * (i % 2 ? 4.0 : 2.0);
            return sum * h / 3.0;
        };
        return leg(start) + leg(end);
    }

    // Light from the static observer at ℓ, at angle ψ to the inward radial, traced until it leaves the lensing region
    WormholeRayFate Shoot(const WormholeParams& p, const double ell, const double psi, WormholeOrbit* out = nullptr)
    {
        auto orbit = LaunchWormholeOrbit(p, ell, -std::cos(psi), std::sin(psi));
        const auto fate = TraceWormholeOrbit(p, orbit, WormholeEllOfRadius(p, WormholeIntegrationRadius(p)));
        if (out) *out = orbit;
        return fate;
    }

    double Determinant(const std::array<WormholeVector, 3>& columns)
    {
        const auto& a = columns[0];
        const auto& b = columns[1];
        const auto& c = columns[2];
        return a[0] * (b[1] * c[2] - b[2] * c[1]) - b[0] * (a[1] * c[2] - a[2] * c[1]) + c[0] * (a[1] * b[2] - a[2] * b[1]);
    }
}

TEST_CASE("Wormhole: shape of the Dneg metric", "[physics][wormhole]")
{
    const auto p = MakeWormholeParams(2.0, 0.6, 1.42953 * 0.5);
    CHECK(p.ThroatRadius == 2.0);
    CHECK(p.HalfLength == Approx(0.3));
    CHECK(p.Mass == Approx(0.5));
    CHECK(LensingWidth(p) == Approx(1.42953 * 0.5));

    // A cylinder of radius ρ for |ℓ| <= a, symmetric about the throat
    CHECK(WormholeRadius(p, 0.0).R == 2.0);
    CHECK(WormholeRadius(p, -0.3).R == 2.0);
    CHECK(WormholeRadius(p, 0.3 + 1e-12).R == Approx(2.0));
    for (const double ell : {0.5, 1.7, 9.0, 140.0})
    {
        INFO("ell = " << ell);
        CHECK(WormholeRadius(p, -ell).R == WormholeRadius(p, ell).R);
        CHECK(WormholeRadius(p, -ell).DR == -WormholeRadius(p, ell).DR);
        constexpr double h = 1e-6;
        CHECK(WormholeRadius(p, ell).DR == Approx((WormholeRadius(p, ell + h).R - WormholeRadius(p, ell - h).R) / (2.0 * h)).epsilon(1e-7));
        CHECK(WormholeRadius(p, ell).D2R
              == Approx((WormholeRadius(p, ell + h).DR - WormholeRadius(p, ell - h).DR) / (2.0 * h)).epsilon(1e-5));
        // x arctan x - ½ ln(1 + x²) by its definition as ∫ arctan
        const double x = 2.0 * (ell - 0.3) / (std::numbers::pi * 0.5);
        CHECK(WormholeRadius(p, ell).R == Approx(2.0 + 0.5 * (x * std::atan(x) - 0.5 * std::log(1.0 + x * x))));
    }
    // Asymptotically flat: r' → 1
    CHECK(WormholeRadius(p, 1e7).DR == Approx(1.0).epsilon(1e-6));

    // The inverse on the outside
    for (const double r : {2.5, 10.0, 300.0}) CHECK(WormholeRadius(p, WormholeEllOfRadius(p, r)).R == Approx(r).epsilon(1e-12));
    CHECK(WormholeEllOfRadius(p, 1.0) == Approx(0.3));

    // M = 0: two flat spaces glued along the cylinder
    const auto flat = MakeWormholeParams(1.0, 2.0, 0.0);
    CHECK(WormholeRadius(flat, 3.0).R == Approx(3.0));
    CHECK(WormholeRadius(flat, -3.0).DR == -1.0);
}

TEST_CASE("Wormhole: embedding diagram", "[physics][wormhole]")
{
    const auto p = MakeWormholeParams(1.0, 0.4, 0.3);
    CHECK(EmbeddingHeight(p, 0.0) == 0.0);
    CHECK(EmbeddingHeight(p, 0.15) == Approx(0.15));
    CHECK(EmbeddingHeight(p, -0.7) == Approx(-EmbeddingHeight(p, 0.7)));
    for (const double ell : {0.6, 1.5, 4.0})
    {
        INFO("ell = " << ell);
        constexpr double h = 1e-4;
        const double slope = (EmbeddingHeight(p, ell + h) - EmbeddingHeight(p, ell - h)) / (2.0 * h);
        const double dr = WormholeRadius(p, ell).DR;
        // dz² + dr² = dℓ²: the surface's meridians have the proper length ℓ
        CHECK(slope * slope + dr * dr == Approx(1.0).epsilon(1e-6));
    }
    // It flattens out: z grows ever slower
    CHECK(EmbeddingHeight(p, 200.0) - EmbeddingHeight(p, 100.0) < EmbeddingHeight(p, 2.0) - EmbeddingHeight(p, 1.0) + 100.0 * 0.1);
}

TEST_CASE("Wormhole: the world map around a mouth", "[physics][wormhole]")
{
    const auto p = Film(3.0);
    const double radius = WormholeIntegrationRadius(p);
    const double ellR = MouthEllAtRadius(p);
    CHECK(WormholeRadius(p, ellR).R == Approx(radius).epsilon(1e-12));
    CHECK(WorldDistanceOfEll(p, ellR, 0.0) == Approx(3.0));
    CHECK(WorldDistanceOfEll(p, ellR, ellR) == Approx(radius));
    CHECK(WorldDistanceOfEll(p, ellR, -ellR) == Approx(radius));
    CHECK(WorldDistanceOfEll(p, ellR, ellR + 5.0) == Approx(radius + 5.0));
    for (const double d : {3.0, 10.0, radius, radius + 40.0})
        CHECK(WorldDistanceOfEll(p, ellR, EllOfWorldDistance(p, ellR, d)) == Approx(d));
    // Proper and world distance agree to within a few per cent inside the region
    CHECK(ellR / (radius - 3.0) == Approx(1.0).epsilon(0.05));
}

TEST_CASE("Wormhole: geodesics conserve their Hamiltonian", "[physics][wormhole]")
{
    const auto p = Film();
    const double ellR = MouthEllAtRadius(p);
    auto light = LaunchWormholeOrbit(p, 10.0, -0.8, 0.6);
    CHECK(WormholeHamiltonian(p, light) == Approx(0.0).margin(1e-15));
    auto fine = light;
    // At the GPU's step RK4 drifts by ~1e-7 (a relative speed error of 1e-7); a quarter of it converges as h⁴
    REQUIRE(TraceWormholeOrbit(p, light, ellR) != WormholeRayFate::StepLimit);
    CHECK(std::abs(WormholeHamiltonian(p, light)) < 1e-6);
    REQUIRE(TraceWormholeOrbit(p, fine, ellR, 0.25) != WormholeRayFate::StepLimit);
    CHECK(std::abs(WormholeHamiltonian(p, fine)) < 1e-9);

    auto particle = LaunchWormholeOrbit(p, 4.0, -0.6, 0.8, 0.5);
    CHECK(WormholeHamiltonian(p, particle) == Approx(-0.5));
    CHECK(particle.E == Approx(1.0 / std::sqrt(0.75)));
    REQUIRE(TraceWormholeOrbit(p, particle, ellR) != WormholeRayFate::StepLimit);
    CHECK(WormholeHamiltonian(p, particle) == Approx(-0.5).epsilon(1e-6));

    // g_tt = -1: nothing pulls, a particle at rest stays at rest
    auto rest = LaunchWormholeOrbit(p, 2.0, 0.0, 0.0, 0.0);
    for (int i = 0; i < 100; ++i) StepWormholeOrbit(p, rest, 0.1);
    CHECK(rest.Ell == 2.0);
    CHECK(rest.T == Approx(10.0));

    // Radially through the throat at constant speed, coming out on the other side
    auto radial = LaunchWormholeOrbit(p, 5.0, -1.0, 0.0, 0.6);
    CHECK(TraceWormholeOrbit(p, radial, ellR) == WormholeRayFate::OtherSide);
    CHECK(radial.PEll == Approx(-0.75));
    CHECK(radial.Phi == 0.0);
}

TEST_CASE("Wormhole: deflection agrees with quadrature", "[physics][wormhole]")
{
    const auto p = Film();
    const double ellR = MouthEllAtRadius(p);
    for (const double b : {0.5, 0.9, 0.999})
    {
        INFO("crossing, B = " << b);
        auto orbit = LaunchWormholeOrbit(p, ellR, -std::sqrt(1.0 - b * b / (WormholeRadius(p, ellR).R * WormholeRadius(p, ellR).R)),
                                         b / WormholeRadius(p, ellR).R);
        REQUIRE(orbit.B == Approx(b));
        REQUIRE(TraceWormholeOrbit(p, orbit, ellR, 0.25) == WormholeRayFate::OtherSide);
        CHECK(orbit.Phi == Approx(SweptAngle(p, b, ellR, orbit.Ell)).margin(1e-7));
    }
    for (const double b : {1.001, 1.3, 4.0})
    {
        INFO("reflected, B = " << b);
        const double r = WormholeRadius(p, ellR).R;
        auto orbit = LaunchWormholeOrbit(p, ellR, -std::sqrt(1.0 - b * b / (r * r)), b / r);
        REQUIRE(TraceWormholeOrbit(p, orbit, ellR, 0.25) == WormholeRayFate::ThisSide);
        CHECK(orbit.Phi == Approx(SweptAngleWithTurn(p, b, ellR, orbit.Ell)).margin(1e-6));
        // At the GPU's step the error stays below a hundredth of a degree
        auto coarse = LaunchWormholeOrbit(p, ellR, -std::sqrt(1.0 - b * b / (r * r)), b / r);
        REQUIRE(TraceWormholeOrbit(p, coarse, ellR) == WormholeRayFate::ThisSide);
        CHECK(coarse.Phi == Approx(SweptAngleWithTurn(p, b, ellR, coarse.Ell)).margin(2e-4));
    }
}

TEST_CASE("Wormhole: the other side fills a disc of angular radius asin(ρ / r)", "[physics][wormhole][validation]")
{
    // The view of the other side from several distances, for several throat radii at the film's a/ρ and W/ρ
    for (const double throat : {0.5, 1.0, 3.0})
    {
        const auto p = Film(throat);
        for (const double distance : {1.5, 4.0, 12.0})
        {
            const double ell = WormholeEllOfRadius(p, distance * throat);
            const double edge = OtherSideAngularRadius(p, ell);
            INFO("rho = " << throat << ", r = " << distance << " rho, edge = " << glm::degrees(edge) << " deg");
            CHECK(edge == Approx(std::asin(1.0 / distance)));
            CHECK(Shoot(p, ell, 0.0) == WormholeRayFate::OtherSide);
            CHECK(Shoot(p, ell, edge * 0.999) == WormholeRayFate::OtherSide);
            CHECK(Shoot(p, ell, edge * 1.001) == WormholeRayFate::ThisSide);
            CHECK(Shoot(p, ell, 0.5 * (edge + std::numbers::pi / 2.0)) == WormholeRayFate::ThisSide);
        }
    }
}

TEST_CASE("Wormhole: near the edge of the disc light winds around the throat", "[physics][wormhole][validation]")
{
    // The Einstein-ring-like images at the rim (the paper's Fig. 6): windings grow without bound towards B = ρ
    const auto p = Film();
    const double ell = WormholeEllOfRadius(p, 6.0);
    const double edge = OtherSideAngularRadius(p, ell);
    WormholeOrbit near;
    WormholeOrbit nearer;
    REQUIRE(Shoot(p, ell, edge * (1.0 - 1e-3), &near) == WormholeRayFate::OtherSide);
    REQUIRE(Shoot(p, ell, edge * (1.0 - 1e-6), &nearer) == WormholeRayFate::OtherSide);
    CHECK(nearer.Phi > near.Phi + 1.0);
}

TEST_CASE("Wormhole: crossing the throat keeps orientation", "[physics][wormhole]")
{
    const WormholeVector n{0.6, 0.0, 0.8};
    // Radial part flips, tangential part carries over (then mirrored)
    const auto inward = CrossThroatVector({-0.6, 0.0, -0.8}, n);
    const auto outward = CrossThroatDirection(n);
    CHECK(inward[0] == Approx(outward[0]));
    CHECK(inward[2] == Approx(outward[2]));
    // As a linear map it is a proper rotation
    const std::array<WormholeVector, 3> columns{CrossThroatVector({1, 0, 0}, n), CrossThroatVector({0, 1, 0}, n),
                                                CrossThroatVector({0, 0, 1}, n)};
    CHECK(Determinant(columns) == Approx(1.0));
    // Going back through the throat restores the vector
    const WormholeVector v{0.3, -0.5, 0.2};
    const auto there = CrossThroatVector(v, n);
    const auto back = CrossThroatVector(there, CrossThroatDirection(n));
    for (std::size_t i = 0; i < 3; ++i) CHECK(back[i] == Approx(v[i]));
}

namespace
{
    struct TwoMouths
    {
        Scene World{"Wormhole"};
        std::uint64_t A = 0, B = 0;
    };

    TwoMouths MakeTwoMouths(const bool paired = true)
    {
        RegisterComponents();
        TwoMouths test;
        const auto a = test.World.CreateEntity("Mouth A");
        const auto b = test.World.CreateEntity("Mouth B");
        test.A = test.World.GuidOf(a);
        test.B = test.World.GuidOf(b);
        test.World.Registry().emplace<TransformComponent>(a, TransformComponent{.Position = glm::dvec3(0.0)});
        test.World.Registry().emplace<TransformComponent>(
            b, TransformComponent{.Position = glm::dvec3(1e6, 0.0, 0.0),
                                  .Rotation = glm::quat(0.70710678f, 0.0f, 0.70710678f, 0.0f)}); // 90° about y
        test.World.Registry().emplace<WormholeComponent>(
            a, WormholeComponent{.ThroatRadius = 100.0, .Length = 1.0, .LensingWidth = 5.0, .Exit = paired ? test.B : 0,
                                 .Sky = "", .FarSky = "assets/backgrounds/MilkyWayTrue.hdr"});
        test.World.Registry().emplace<WormholeComponent>(
            b, WormholeComponent{.ThroatRadius = 100.0, .Length = 1.0, .LensingWidth = 5.0, .Exit = paired ? test.A : 0,
                                 .Sky = "assets/backgrounds/MilkyWayTrue.hdr"});
        return test;
    }
}

TEST_CASE("Wormhole: mouths, pairing and universes", "[simulation][wormhole]")
{
    auto test = MakeTwoMouths();
    const auto mouths = CollectMouths(test.World);
    REQUIRE(mouths.size() == 2);
    const int a = mouths[0].Guid == test.A ? 0 : 1;
    const int b = 1 - a;
    CHECK(mouths[static_cast<std::size_t>(a)].Pair == b);
    CHECK(mouths[static_cast<std::size_t>(b)].Pair == a);
    CHECK(mouths[0].Radius == Approx(WormholeIntegrationRadius(MakeWormholeParams(100.0, 1.0, 5.0))));
    CHECK(UniverseSky(mouths, glm::dvec3(10.0, 0.0, 0.0)).empty());
    CHECK(UniverseSky(mouths, glm::dvec3(9e5, 0.0, 0.0)) == "assets/backgrounds/MilkyWayTrue.hdr");
    CHECK(WormholeSecondSky(mouths) == "assets/backgrounds/MilkyWayTrue.hdr");
    CHECK_FALSE(WormholeSkyWarning(mouths));

    auto unpaired = MakeTwoMouths(false);
    for (const auto& mouth : CollectMouths(unpaired.World)) CHECK(mouth.Pair == -1);
}

TEST_CASE("Wormhole: a camera flies through the throat to the paired mouth", "[simulation][wormhole]")
{
    auto test = MakeTwoMouths();
    const auto mouths = CollectMouths(test.World);
    const int a = mouths[0].Guid == test.A ? 0 : 1;

    // Moving along -x into mouth A, 5 m past its throat (ρ = 100 m)
    const glm::dvec3 front(-1.0, 0.0, 0.0);
    const auto crossing = CrossWormholes(mouths, glm::dvec3(102.0, 0.0, 0.0), glm::dvec3(95.0, 0.0, 0.0), front,
                                         glm::dvec3(0.0, 1.0, 0.0), front * 10.0);
    REQUIRE(crossing);
    CHECK(crossing->From == a);
    CHECK(crossing->To == 1 - a);
    // 5 m above B's throat, moving away from it; B's frame is turned 90° about y, and the mirror flips local z
    const glm::dvec3 centerB(1e6, 0.0, 0.0);
    const glm::dvec3 offset = crossing->Position - centerB;
    CHECK(glm::length(offset) == Approx(105.0));
    CHECK(glm::dot(glm::normalize(offset), glm::normalize(crossing->Front)) == Approx(1.0));
    CHECK(glm::length(crossing->Velocity) == Approx(10.0));
    CHECK(glm::length(crossing->Up) == Approx(1.0));
    CHECK(glm::dot(crossing->Up, crossing->Front) == Approx(0.0).margin(1e-12));
    // The local direction (1, 0, 0) of A is (1, 0, 0) of B after the mirror: B's local x is world -z
    CHECK(offset.z == Approx(-105.0));

    // Back through B's throat lands where it started, facing the other way
    const auto back = CrossWormholes(mouths, crossing->Position, crossing->Position - crossing->Front * 10.0, -crossing->Front,
                                     crossing->Up);
    REQUIRE(back);
    CHECK(back->To == a);
    // 5 m into B's throat comes out 5 m above A's, along A's local x again
    CHECK(back->Position.x == Approx(105.0));
    CHECK(back->Position.y == Approx(0.0).margin(1e-9));
    CHECK(back->Position.z == Approx(0.0).margin(1e-9));
    CHECK(back->Front.x == Approx(1.0));

    // A move that stays outside crosses nothing
    CHECK_FALSE(CrossWormholes(mouths, glm::dvec3(300.0, 0.0, 0.0), glm::dvec3(200.0, 50.0, 0.0), front, glm::dvec3(0.0, 1.0, 0.0)));

    // An unpaired mouth stops the camera at its throat
    auto lone = MakeTwoMouths(false);
    const auto stopped = CrossWormholes(CollectMouths(lone.World), glm::dvec3(102.0, 0.0, 0.0), glm::dvec3(95.0, 0.0, 0.0), front,
                                        glm::dvec3(0.0, 1.0, 0.0));
    REQUIRE(stopped);
    CHECK(stopped->To == -1);
    CHECK(stopped->Position.x == Approx(100.0));
}

TEST_CASE("Wormhole: FillWormholeData uploads the mouths", "[rendering][wormhole]")
{
    auto test = MakeTwoMouths();
    const auto mouths = CollectMouths(test.World);
    RaytraceParamsGpu params{};
    RenderFrame frame;
    frame.LengthUnitM = 10.0;
    FillWormholeData(params, mouths, frame);
    CHECK(params.WormholeHeader.x == 2.0f);
    const int b = mouths[0].Guid == test.B ? 0 : 1;
    const auto* mouthB = &params.Wormholes[static_cast<std::size_t>(b) * kWormholeVec4s];
    CHECK(mouthB[0].x == Approx(1e5));
    CHECK(mouthB[0].w == Approx(10.0));
    CHECK(mouthB[3].w == Approx(mouths[static_cast<std::size_t>(b)].Radius / 10.0));
    CHECK(mouthB[4].y == static_cast<float>(1 - b));
    CHECK(mouthB[4].z == 1.0f);  // its side shows the second sky
    const auto* mouthA = &params.Wormholes[static_cast<std::size_t>(1 - b) * kWormholeVec4s];
    CHECK(mouthA[4].z == 0.0f);
    CHECK(mouthA[4].w == 1.0f);
    // Frame columns are unit vectors
    CHECK(glm::length(glm::vec3(mouthB[1])) == Approx(1.0f));

    const auto overlay = WormholeEmbeddingOverlay(test.World, 4.0, 4, 2, 8);
    CHECK(overlay.size() == 2 * (4 * 96 + 5 * 8));
}
