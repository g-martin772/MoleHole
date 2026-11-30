#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

import GPP;
import MoleHole;
import glm;
import std;

using namespace GPP;
using namespace MoleHole;
using Catch::Approx;

// Bronnikov's regular magnetic black hole and light in its nonlinear electrodynamics. Reference values were computed
// independently (bisection, golden section and dense scans in Python of f(r) = 1 - (2M/r)(1 - tanh(q²/2Mr)) and of the
// NED factor h(s) checked against finite differences of L(F) = F sech²(a (F/2)^¼)). See docs/notes/bronnikov.md.
namespace
{
    constexpr double kHalfPi = std::numbers::pi / 2.0;

    KerrNewmanParams Bronnikov(const double q, const bool ned = true)
    {
        auto p = MakeKerrNewmanParams(static_cast<std::int32_t>(MetricKind::ReissnerNordstrom), 1.0, 0.0, q,
                                      Electrodynamics::Bronnikov);
        p.NedPhotons = ned;
        return p;
    }

    // Equatorial photon from r = 50 M, inwards, with impact parameter b, integrated until it leaves 60 M or ends.
    GeodesicState<double> ShootPhoton(const KerrNewmanParams& p, const double b)
    {
        auto photon = MakeGeodesic<double>(p, GeodesicKind::Null, 50.0, kHalfPi, 0.0, 1.0, b, 0.0, -1.0);
        REQUIRE(photon);
        GeodesicTolerance tolerance;
        tolerance.MaxSteps = 200000;
        IntegrateGeodesic(p, *photon, tolerance,
                          [](const GeodesicVector<double>& y, const GeodesicVector<double>&, const double) -> std::optional<double>
                          {
                              if (y[0] > 60.0) return std::nullopt;
                              return 1.0;
                          });
        return *photon;
    }

    bool Escaped(const GeodesicState<double>& state) { return state.Status == GeodesicStatus::Ok && state.R > 59.0; }
}

TEST_CASE("Bronnikov: parameters keep only the magnetic charge", "[physics][bronnikov]")
{
    const auto charged = MakeKerrNewmanParams(static_cast<std::int32_t>(MetricKind::KerrNewman), 2.0, 0.7, 0.5,
                                              Electrodynamics::Bronnikov);
    CHECK(charged.SpinParameter == 0.0);
    CHECK(charged.Charge == 0.0);
    CHECK(charged.MagneticCharge == Approx(1.0));
    CHECK(IsBronnikov(charged));

    // The uncharged solutions drop the charge: Schwarzschild
    const auto kerr = MakeKerrNewmanParams(static_cast<std::int32_t>(MetricKind::Kerr), 2.0, 0.7, 0.5, Electrodynamics::Bronnikov);
    CHECK_FALSE(IsBronnikov(kerr));
    CHECK(OuterHorizonRadius(kerr) == Approx(4.0));

    BlackHoleComponent hole{.Spin = 0.9, .Charge = 0.8, .ChargeTheory = Electrodynamics::Bronnikov};
    const auto metric = BlackHoleMetric(hole);
    CHECK(metric.SpinParameter == 0.0);
    CHECK(metric.MagneticCharge == Approx(0.8));

    const auto applied = ApplySolution(static_cast<std::int32_t>(MetricKind::ReissnerNordstrom), 3.0, metric);
    CHECK(applied.Mass == 3.0);
    CHECK(applied.MagneticCharge == Approx(2.4));
}

TEST_CASE("Bronnikov: mass function and its derivatives", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);
    // Far away it is the Schwarzschild mass, in the core it vanishes faster than any power
    CHECK(MassFunction(p, 1e4).M == Approx(1.0).epsilon(1e-4));
    CHECK(MassFunction(p, 0.01).M < 1e-12);
    CHECK(MassFunction(p, 1.3).M == Approx(1.0 - std::tanh(0.64 / 2.6)));

    for (const double r : {0.3, 1.0, 2.5, 7.0})
    {
        INFO("r = " << r);
        constexpr double h = 1e-5;
        const auto m = MassFunction(p, r);
        CHECK(m.DM == Approx((MassFunction(p, r + h).M - MassFunction(p, r - h).M) / (2.0 * h)).epsilon(1e-6));
        CHECK(m.D2M == Approx((MassFunction(p, r + h).DM - MassFunction(p, r - h).DM) / (2.0 * h)).epsilon(1e-5));
        const auto f = StaticLapse(p, r);
        CHECK(f.F == Approx(HorizonDelta(p, r) / (r * r)));
        CHECK(f.DF == Approx((StaticLapse(p, r + h).F - StaticLapse(p, r - h).F) / (2.0 * h)).epsilon(1e-6));
        CHECK(f.D2F == Approx((StaticLapse(p, r + h).DF - StaticLapse(p, r - h).DF) / (2.0 * h)).epsilon(1e-5));
    }
}

TEST_CASE("Bronnikov: horizons", "[physics][bronnikov]")
{
    const std::array<std::array<double, 3>, 3> cases{{
        {0.5, 0.059660973711840086, 1.8662408357449973},
        {0.8, 0.22813097095479978, 1.6069004195468708},
        {1.0, 0.5357187167428932, 1.2277069621305674},
    }};
    for (const auto& [q, inner, outer] : cases)
    {
        INFO("q = " << q);
        const auto p = Bronnikov(q);
        REQUIRE(HasHorizon(p));
        CHECK(InnerHorizonRadius(p) == Approx(inner).epsilon(1e-9));
        CHECK(OuterHorizonRadius(p) == Approx(outer).epsilon(1e-9));
        CHECK(std::abs(HorizonDelta(p, OuterHorizonRadius(p))) < 1e-12);
        CHECK(std::abs(HorizonDelta(p, InnerHorizonRadius(p))) < 1e-12);
        CHECK(CaptureRadius(p) == OuterHorizonRadius(p));
        CHECK(ErgosphereRadius(p, 0.3) == OuterHorizonRadius(p));
    }

    // Tiny charge: Reissner–Nordström outside (r+ ≈ 2M - q²/2M), a tiny inner horizon (r- ≈ q² / ln(4/r-))
    const auto small = Bronnikov(1e-3);
    CHECK(OuterHorizonRadius(small) == Approx(2.0 - 0.5e-6).epsilon(1e-12));
    CHECK(InnerHorizonRadius(small) > 0.0);
    CHECK(InnerHorizonRadius(small) < 1e-6);

    // The horizons merge at the extremal charge
    CHECK(HasHorizon(Bronnikov(kBronnikovExtremalCharge - 1e-6)));
    CHECK_FALSE(HasHorizon(Bronnikov(kBronnikovExtremalCharge + 1e-6)));
    const auto nearExtremal = Bronnikov(kBronnikovExtremalCharge - 1e-9);
    CHECK(OuterHorizonRadius(nearExtremal) == Approx(0.8712468).epsilon(1e-3));
    CHECK(InnerHorizonRadius(nearExtremal) == Approx(0.8712468).epsilon(1e-3));

    // Without a horizon nothing is captured but rays aimed at the very centre
    const auto regular = Bronnikov(1.5, false);
    CHECK(OuterHorizonRadius(regular) == 0.0);
    CHECK(CaptureRadius(regular) == Approx(kRegularCoreRadiusM));
    CHECK(PhotonCaptureRadius(regular) == Approx(kRegularCoreRadiusM));
}

TEST_CASE("Bronnikov: NED angular factor of light", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);
    CHECK(NedAngularFactor(Bronnikov(0.8, false), 1.0).H == 1.0);
    CHECK(NedAngularFactor(MakeKerrNewmanParams(2, 1.0, 0.0, 0.8), 1.0).H == 1.0);

    // Far away h = 1 - 3s²/2, s = q² / 2Mr
    const double far = 1e3;
    const double s = 0.64 / (2.0 * far);
    CHECK(NedAngularFactor(p, far).H == Approx(1.0 - 1.5 * s * s).epsilon(1e-10));

    // Values of h(s) against the independent evaluation through L(F)
    const auto atS = [&](const double sValue) { return NedAngularFactor(p, 0.64 / (2.0 * sValue)).H; };
    CHECK(atS(0.3456892333014243) == Approx(0.8263580739763206).epsilon(1e-9));
    CHECK(atS(0.6147320458520643) == Approx(0.48276575116421716).epsilon(1e-9));
    CHECK(atS(1.0931653398298289) == Approx(-0.45162734661780535).epsilon(1e-9));

    // h = 0 at the optical boundary
    CHECK(NedOpticalBoundaryRadius(p) == Approx(0.64 / (2.0 * kNedOpticalBoundaryS)));
    CHECK(std::abs(NedAngularFactor(p, NedOpticalBoundaryRadius(p)).H) < 1e-12);

    for (const double r : {0.4, 0.9, 2.0, 6.0})
    {
        INFO("r = " << r);
        constexpr double h = 1e-6;
        CHECK(NedAngularFactor(p, r).DH
              == Approx((NedAngularFactor(p, r + h).H - NedAngularFactor(p, r - h).H) / (2.0 * h)).epsilon(1e-6));
    }

    // Inside the horizon while there is one, outside the core once there is none
    CHECK(NedOpticalBoundaryRadius(p) < OuterHorizonRadius(p));
    CHECK(PhotonCaptureRadius(p) == OuterHorizonRadius(p));
    const auto regular = Bronnikov(1.5);
    CHECK(PhotonCaptureRadius(regular) == Approx(2.25 / (2.0 * kNedOpticalBoundaryS)));
}

TEST_CASE("Bronnikov: light rings and the shadow", "[physics][bronnikov]")
{
    // q → 0: Schwarzschild, 3M and √27 M
    const auto schwarzschildLike = StaticLightRing(Bronnikov(1e-4));
    CHECK(schwarzschildLike.Radius == Approx(3.0).epsilon(1e-6));
    CHECK(schwarzschildLike.ImpactParameter == Approx(std::sqrt(27.0)).epsilon(1e-8));

    // Null geodesics of the metric and of the NED effective metric (references from dense scans, step 1e-5 M)
    const auto metricRing = StaticLightRing(Bronnikov(0.8, false));
    CHECK(metricRing.Radius == Approx(2.49019).margin(2e-5));
    CHECK(metricRing.ImpactParameter == Approx(4.5502949486146).epsilon(1e-9));
    const auto nedRing = StaticLightRing(Bronnikov(0.8));
    CHECK(nedRing.Radius == Approx(2.51385).margin(2e-5));
    CHECK(nedRing.ImpactParameter == Approx(4.606908894739913).epsilon(1e-9));

    // The photon orbit of the metric is where circular orbits stop being timelike
    const auto p = Bronnikov(0.8);
    const double photonOrbit = PhotonOrbitRadius(p, OrbitDirection::Prograde);
    CHECK(photonOrbit == Approx(metricRing.Radius).epsilon(1e-9));
    CHECK(CircularOrbitNorm(p, photonOrbit * 1.001, OrbitDirection::Prograde) > 0.0);
    CHECK(CircularOrbitNorm(p, photonOrbit * 0.999, OrbitDirection::Prograde) < 0.0);

    // Past extremal the metric has no light ring any more, the effective metric still has one
    CHECK(std::isnan(StaticLightRing(Bronnikov(1.2, false)).Radius));
    CHECK(StaticLightRing(Bronnikov(1.2)).ImpactParameter == Approx(3.529899816471829).epsilon(1e-8));
}

TEST_CASE("Bronnikov: ISCO and disk", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);
    const double isco = ProgradeIscoRadius(p);
    CHECK(isco > PhotonOrbitRadius(p, OrbitDirection::Prograde));
    CHECK(isco < 6.0);
    // E(r) has its minimum there
    CHECK(CircularOrbitEnergy(p, isco) < CircularOrbitEnergy(p, isco * 1.01));
    CHECK(CircularOrbitEnergy(p, isco) < CircularOrbitEnergy(p, isco * 0.99));
    CHECK(RadiativeEfficiency(p) > RadiativeEfficiency({.Mass = 1.0}));

    const auto profile = BuildDiskProfile(p, 10.0, 0.1, 20.0);
    CHECK(profile.InnerRadius == Approx(isco));
    CHECK(profile.PeakTemperature > 0.0);
}

TEST_CASE("Bronnikov: photons on the effective metric", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);

    // The launch is null on the effective metric and travels along the requested ray, not the wave vector
    const std::array<double, 3> n{-0.6, 0.48, 0.64};
    for (const double r : {2.2, 4.0})
    {
        INFO("r = " << r);
        const auto photon = MakePhotonFromZamoDirection<double>(p, r, 1.1, 0.0, n);
        REQUIRE(photon);
        CHECK(std::abs(GeodesicHamiltonian(p, *photon)) < 1e-12);
        const auto dy = GeodesicDerivative(p, *photon);
        const double f = StaticLapse(p, r).F;
        const std::array<double, 3> ray{dy[0] / std::sqrt(f), r * dy[1], r * std::sin(1.1) * dy[4]};
        const double length = std::sqrt(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
        for (std::size_t i = 0; i < 3; ++i) CHECK(ray[i] / length == Approx(n[i]).margin(1e-12));
    }

    // Rays just outside the NED shadow escape, just inside are captured; with metric photons the shadow is smaller
    const double bNed = StaticLightRing(p).ImpactParameter;
    CHECK(Escaped(ShootPhoton(p, bNed * 1.002)));
    CHECK(ShootPhoton(p, bNed * 0.998).Status == GeodesicStatus::Captured);
    const auto metricOnly = Bronnikov(0.8, false);
    const double bMetric = StaticLightRing(metricOnly).ImpactParameter;
    const double between = 0.5 * (bMetric + bNed);
    CHECK(Escaped(ShootPhoton(metricOnly, between)));
    CHECK(ShootPhoton(p, between).Status == GeodesicStatus::Captured);

    // The Hamiltonian and the total angular momentum stay conserved along a ray that winds near the light ring
    // Total angular momentum just above the critical one: it winds near the light ring and comes back out
    const double pTheta = std::sqrt(1.01 * bNed * 1.01 * bNed - 9.0 / (std::sin(1.2) * std::sin(1.2)));
    auto winding = MakeGeodesic<double>(p, GeodesicKind::Null, 30.0, 1.2, 0.0, 1.0, 3.0, pTheta, -1.0);
    REQUIRE(winding);
    const double carter = CarterConstant(p, *winding);
    AdvanceGeodesic(p, *winding, 40.0);
    REQUIRE(winding->Status == GeodesicStatus::Ok);
    CHECK(std::abs(GeodesicHamiltonian(p, *winding)) < 1e-8);
    CHECK(CarterConstant(p, *winding) == Approx(carter).epsilon(1e-8));
}

TEST_CASE("Bronnikov: a horizonless object absorbs light at the NED optical boundary", "[physics][bronnikov]")
{
    const auto p = Bronnikov(1.5);
    REQUIRE_FALSE(HasHorizon(p));
    const auto absorbed = ShootPhoton(p, 1.0);
    CHECK(absorbed.Status == GeodesicStatus::Absorbed);
    CHECK(absorbed.R <= NedOpticalBoundaryRadius(p));
    CHECK(absorbed.R > 0.5 * NedOpticalBoundaryRadius(p));

    // On null geodesics of the metric the same ray passes the regular core and comes out again
    CHECK(Escaped(ShootPhoton(Bronnikov(1.5, false), 1.0)));
}

TEST_CASE("Bronnikov: timelike geodesics follow the metric, not the NED optics", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);
    auto orbit = MakeCircularOrbit<double>(p, 8.0, OrbitDirection::Prograde);
    REQUIRE(orbit);
    AdvanceGeodesic(p, *orbit, 2000.0);
    REQUIRE(orbit->Status == GeodesicStatus::Ok);
    CHECK(orbit->R == Approx(8.0).epsilon(1e-7));
    CHECK(GeodesicHamiltonian(p, *orbit) == Approx(-0.5).epsilon(1e-9));
}

TEST_CASE("Bronnikov: tidal tensor of a static observer", "[physics][bronnikov]")
{
    const auto p = Bronnikov(0.8);
    for (const double r : {1.8, 3.0, 10.0})
    {
        INFO("r = " << r);
        const auto f = StaticLapse(p, r);
        const auto tidal = TidalTensor(p, r, 1.0, Vector3{0.0, 0.0, 0.0});
        CHECK(tidal[0][0] == Approx(0.5 * f.D2F));
        CHECK(tidal[1][1] == Approx(0.5 * f.DF / r));
        CHECK(tidal[2][2] == Approx(0.5 * f.DF / r));
        CHECK(tidal[0][1] == Approx(0.0).margin(1e-15));
    }
    // Far away it is Reissner–Nordström's, f ≈ 1 - 2M/r + q²/r²: E_rr = -2M/r³ + 3q²/r⁴
    const auto far = TidalTensor(p, 40.0, 1.0, Vector3{0.0, 0.0, 0.0});
    CHECK(far[0][0] == Approx(-2.0 / std::pow(40.0, 3) + 3.0 * 0.64 / std::pow(40.0, 4)).epsilon(1e-4));
}

TEST_CASE("Bronnikov: FillMetricData uploads the hole the tracer integrates", "[rendering][metric][bronnikov]")
{
    RaytraceParamsGpu params{};
    params.NumBlackHoles = 1;
    params.MetricType = static_cast<std::int32_t>(MetricKind::ReissnerNordstrom);
    params.DiskAccretionRate = 0.1f;
    params.BlackHoles[0].Mass = 2.0f;
    params.BlackHoles[0].MassSolar = 10.0f;
    params.BlackHoles[0].Charge = 0.8f;
    params.HolePrecision[0].z = 1.0f;

    MetricCache cache;
    FillMetricData(params, cache);
    const auto& hole = params.BlackHoles[0];
    CHECK(hole.Spin == 0.0f);
    CHECK(hole.Charge == Approx(0.8f));
    CHECK(params.HolePrecision[0].z == 1.0f);
    const double horizon = static_cast<double>(hole.HorizonRadius) + static_cast<double>(params.HolePrecision[0].y);
    CHECK(horizon == Approx(2.0 * 1.6069004195468708).epsilon(1e-6));
    CHECK(hole.IscoRadius == Approx(2.0 * ProgradeIscoRadius(Bronnikov(0.8))).epsilon(1e-5));

    // Filling in again changes nothing and needs no recomputation
    FillMetricData(params, cache);
    CHECK(cache.Misses == 1);
    CHECK(hole.Charge == Approx(0.8f));

    // A horizonless object stops rays at its optical boundary, or with metric photons only at the core
    params.BlackHoles[0].Charge = 1.5f;
    FillMetricData(params, cache);
    CHECK(hole.HorizonRadius == Approx(2.0 * 2.25 / (2.0 * kNedOpticalBoundaryS)).epsilon(1e-5));
    params.SpacetimeOptions.x = 0.0f;
    FillMetricData(params, cache);
    CHECK(hole.HorizonRadius == Approx(2.0 * kRegularCoreRadiusM).epsilon(1e-5));

    // Under Kerr the charge is dropped: Schwarzschild
    params.MetricType = static_cast<std::int32_t>(MetricKind::Kerr);
    params.BlackHoles[0].Charge = 0.8f;
    FillMetricData(params, cache);
    CHECK(hole.Charge == 0.0f);
    CHECK(hole.HorizonRadius == Approx(4.0f));
}

TEST_CASE("Bronnikov: FillSceneData marks the magnetic charge", "[rendering][bronnikov]")
{
    RegisterComponents();
    Scene scene{"Bronnikov"};
    const auto entity = scene.CreateEntity("Hole");
    scene.Registry().emplace<TransformComponent>(entity, TransformComponent{});
    scene.Registry().emplace<BlackHoleComponent>(
        entity, BlackHoleComponent{.Spin = 0.5, .Charge = 0.8, .ChargeTheory = Electrodynamics::Bronnikov});
    RaytraceParamsGpu params{};
    FillSceneData(params, scene, RenderFrame{});
    REQUIRE(params.NumBlackHoles == 1);
    CHECK(params.HolePrecision[0].z == 1.0f);
    CHECK(params.BlackHoles[0].Charge == Approx(0.8f));
    CHECK(params.BlackHoles[0].Spin == 0.0f);
}

TEST_CASE("Bronnikov: render warning for a horizonless object", "[rendering][bronnikov]")
{
    RegisterComponents();
    Scene scene{"Bronnikov"};
    const auto entity = scene.CreateEntity("Hole");
    scene.Registry().emplace<BlackHoleComponent>(entity, BlackHoleComponent{.Charge = 1.5, .ChargeTheory = Electrodynamics::Bronnikov});
    const auto warnings = CollectRenderWarnings(scene, Spacetime::ReissnerNordstrom);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].starts_with("Bronnikov object without a horizon"));
    CHECK(CollectRenderWarnings(scene, Spacetime::Kerr).empty());
}
