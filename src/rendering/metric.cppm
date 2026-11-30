export module MoleHole:Rendering.Metric;

import std;
import GPP;

// Characteristic radii of the Kerr–Newman family in Boyer–Lindquist coordinates (G = c = 1), and of Bronnikov's
// regular magnetic black hole. Schwarzschild (a = Q = 0), Kerr (Q = 0) and Reissner–Nordström (a = 0) are special
// cases of Kerr–Newman. Bronnikov (2001) is static and spherically symmetric, Schwarzschild with a mass function m(r);
// it is written as Kerr–Newman with M replaced by m(r) in Δ, so every Carter-form expression carries over with a = 0.
// Background and sources: docs/notes/metric_rendering.md, docs/notes/bronnikov.md
export namespace MoleHole
{
    enum class MetricKind : std::int32_t { Schwarzschild = 0, Kerr = 1, ReissnerNordstrom = 2, KerrNewman = 3 };

    // What the charge q* of a hole is. Maxwell: an electric charge, Kerr–Newman family. Bronnikov: a magnetic
    // monopole in Bronnikov's nonlinear electrodynamics (NED), L(F) = F sech²(a (F/2)^¼), which makes the hole regular
    // (no singularity) and static: spin does not enter, as there is no exact rotating solution.
    enum class Electrodynamics : std::int32_t { Maxwell = 0, Bronnikov = 1 };

    // Thorne (1974) limit: the spin disk accretion can bring a hole to, and the edge of the default spin range.
    constexpr double kMaxHorizonParameter = 0.998;
    // Near-extremal holes, beyond the Thorne limit (Interstellar's Gargantua: a/M = 1 - 1.3e-14), may come up to
    // 1 - kMinExtremalGap. Closer to 1 the gap is no longer resolved by double precision near r = M.
    constexpr double kMinExtremalGap = 1e-15;
    constexpr double kExtremalHorizonParameter = 1.0 - kMinExtremalGap;
    // Radius (in M) the integrator treats as captured when there is no horizon; numerical, not physical.
    constexpr double kNakedCaptureRadiusM = 0.05;
    // Bronnikov without a horizon has a regular (de Sitter-like) core: rays pass through it. Only rays aimed at r = 0
    // to within this radius (in M), where spherical coordinates are singular, are stopped. Numerical, not physical.
    constexpr double kRegularCoreRadiusM = 1e-3;
    // Bronnikov's charge g/M at which the two horizons merge (r = 0.8712 M); above it there is no horizon.
    constexpr double kBronnikovExtremalCharge = 1.055394793925143;
    // s = g² / (2 M r) at which the NED effective light cone degenerates (h = 0, see NedAngularFactor).
    constexpr double kNedOpticalBoundaryS = 0.8860754090958127;

    struct KerrNewmanParams
    {
        double Mass{1.0};
        double SpinParameter{0.0}; // a = J / M, in units of length, >= 0 (the sign of the spin flips the spin axis)
        double Charge{0.0};        // geometrized electric charge |Q|
        // Bronnikov: geometrized magnetic charge g. Non-zero only with SpinParameter = Charge = 0; the metric is then
        // f(r) = 1 - 2 m(r) / r with m(r) = M (1 - tanh(g² / (2 M r))).
        double MagneticCharge{0.0};
        // Light in NED does not follow null geodesics of the metric but of an effective (Novello) metric. true: the
        // effective metric (physical); false: null geodesics of g, for comparison. Only matters with MagneticCharge.
        bool NedPhotons{true};
    };

    [[nodiscard]] inline bool IsBronnikov(const KerrNewmanParams& p) { return p.MagneticCharge > 0.0 && p.Mass > 0.0; }

    // `spin` and `charge` are the dimensionless BlackHoleComponent fields a/M and Q/M. The metric type zeroes the
    // parameters it does not model. Nothing is clamped: a² + Q² > M² is a naked singularity (HasHorizon is false).
    // Only |a| and |Q| enter the metric; a negative spin is handled by reversing the spin axis (BlackHoleSignedSpin).
    // A Bronnikov charge is kept by the charged metric types (Reissner–Nordström, Kerr–Newman); the spin is dropped.
    [[nodiscard]] inline KerrNewmanParams MakeKerrNewmanParams(const std::int32_t metricType, const double mass,
                                                                const double spin, const double charge,
                                                                const Electrodynamics electrodynamics = Electrodynamics::Maxwell)
    {
        const auto kind = static_cast<MetricKind>(metricType);
        const bool rotating = kind == MetricKind::Kerr || kind == MetricKind::KerrNewman;
        const bool charged = kind == MetricKind::ReissnerNordstrom || kind == MetricKind::KerrNewman;
        const double m = std::max(mass, 0.0);
        if (electrodynamics == Electrodynamics::Bronnikov)
        {
            return KerrNewmanParams{.Mass = m, .MagneticCharge = charged ? std::abs(charge) * m : 0.0};
        }

        // a* = 1 exactly is the degenerate limit (ISCO on the horizon); the closest the metric resolves is used instead
        double a = rotating ? std::abs(spin) : 0.0;
        if (a > kExtremalHorizonParameter && a <= 1.0) a = kExtremalHorizonParameter;

        return KerrNewmanParams{.Mass = m, .SpinParameter = a * m, .Charge = charged ? std::abs(charge) * m : 0.0};
    }

    // A hole's full parameters (`unit`, Mass = 1, as BlackHoleMetric gives them) under the render setting
    // spacetime.solution, scaled to `mass`.
    [[nodiscard]] inline KerrNewmanParams ApplySolution(const std::int32_t metricType, const double mass,
                                                        const KerrNewmanParams& unit)
    {
        const double m = unit.Mass > 0.0 ? unit.Mass : 1.0;
        const bool magnetic = unit.MagneticCharge > 0.0;
        auto out = MakeKerrNewmanParams(metricType, mass, unit.SpinParameter / m, (magnetic ? unit.MagneticCharge : unit.Charge) / m,
                                        magnetic ? Electrodynamics::Bronnikov : Electrodynamics::Maxwell);
        out.NedPhotons = unit.NedPhotons;
        return out;
    }

    // The mass function of Δ = r² - 2 m(r) r + a² + Q² and its first two derivatives: m = M for Kerr–Newman.
    struct MassFunctionValue
    {
        double M{0.0}, DM{0.0}, D2M{0.0};
    };

    // Bronnikov: m = M (1 - tanh s), s = g² / (2 M r). Written with e = exp(-2s): 1 - tanh s = 2e / (1 + e) and
    // sech² s = 4e / (1 + e)², which keep their relative precision in the core, where m falls off as e.
    [[nodiscard]] inline MassFunctionValue MassFunction(const KerrNewmanParams& p, const double r)
    {
        if (!IsBronnikov(p)) return {p.Mass, 0.0, 0.0};
        if (!(r > 0.0)) return {0.0, 0.0, 0.0};
        const double s = p.MagneticCharge * p.MagneticCharge / (2.0 * p.Mass * r);
        const double e = std::exp(-2.0 * s);
        const double t = (1.0 - e) / (1.0 + e);
        const double sech2 = 4.0 * e / ((1.0 + e) * (1.0 + e));
        return MassFunctionValue{
            .M = p.Mass * 2.0 * e / (1.0 + e),
            .DM = p.Mass * s * sech2 / r,
            .D2M = -2.0 * p.Mass * s * sech2 * (1.0 - s * t) / (r * r),
        };
    }

    // f(r) = -g_tt = 1/g_rr of a static, spherically symmetric hole (a = 0) and its derivatives: Δ / r².
    struct LapseValue
    {
        double F{1.0}, DF{0.0}, D2F{0.0};
    };

    [[nodiscard]] inline LapseValue StaticLapse(const KerrNewmanParams& p, const double r)
    {
        const auto m = MassFunction(p, r);
        const double q2 = p.Charge * p.Charge;
        return LapseValue{
            .F = 1.0 - 2.0 * m.M / r + q2 / (r * r),
            .DF = 2.0 * m.M / (r * r) - 2.0 * m.DM / r - 2.0 * q2 / (r * r * r),
            .D2F = -4.0 * m.M / (r * r * r) + 4.0 * m.DM / (r * r) - 2.0 * m.D2M / r + 6.0 * q2 / (r * r * r * r),
        };
    }

    // Photon propagation in Bronnikov's NED (Novello et al. 2000): light follows null geodesics of the effective metric
    // g_eff^μν = L_F g^μν - 4 L_FF F^μ_α F^αν. For the radial magnetic field it is g^μν with the angular part scaled
    // by h = Φ / L_F, Φ = L_F + 2 F L_FF; with s = g² / (2 M r) and T = tanh s,
    //   h = 1 + s (3 s T² - s - 5 T) / (2 (2 - s T)),
    // 1 for Maxwell and far away (1 - 3s²/2), 0 at s = kNedOpticalBoundaryS. Inside that radius the effective light
    // cone is degenerate and geometric optics does not apply; rays reaching it are absorbed.
    struct NedOpticsValue
    {
        double H{1.0}, DH{0.0}; // h and dh/dr
    };

    [[nodiscard]] inline bool UsesNedOptics(const KerrNewmanParams& p) { return IsBronnikov(p) && p.NedPhotons; }

    [[nodiscard]] inline NedOpticsValue NedAngularFactor(const KerrNewmanParams& p, const double r)
    {
        if (!UsesNedOptics(p) || !(r > 0.0)) return {};
        const double s = p.MagneticCharge * p.MagneticCharge / (2.0 * p.Mass * r);
        const double t = std::tanh(s);
        const double sech2 = 1.0 - t * t;
        const double n = s * (3.0 * s * t * t - s - 5.0 * t);
        const double d = 2.0 * (2.0 - s * t);
        const double dn = (3.0 * s * t * t - s - 5.0 * t) + s * (3.0 * t * t + 6.0 * s * t * sech2 - 1.0 - 5.0 * sech2);
        const double dd = -2.0 * (t + s * sech2);
        const double dhds = (dn * d - n * dd) / (d * d);
        return NedOpticsValue{.H = 1.0 + n / d, .DH = -dhds * s / r};
    }

    // Radius where the NED effective light cone degenerates (h = 0); 0 when light follows the metric.
    [[nodiscard]] inline double NedOpticalBoundaryRadius(const KerrNewmanParams& p)
    {
        if (!UsesNedOptics(p)) return 0.0;
        return p.MagneticCharge * p.MagneticCharge / (2.0 * p.Mass * kNedOpticalBoundaryS);
    }

    // Horizons of Bronnikov's hole: the roots of x f(x) = x - 4e / (1 + e), e = exp(-b / x), x = r / M, b = (g / M)².
    // That function is positive near 0 and at 2 with a single minimum in between; it is negative there exactly when
    // there are horizons (g < kBronnikovExtremalCharge M).
    struct BronnikovHorizons
    {
        bool Exists{false};
        double Outer{0.0}, Inner{0.0}; // in units of the caller's mass
    };

    [[nodiscard]] inline BronnikovHorizons SolveBronnikovHorizons(const KerrNewmanParams& p)
    {
        if (!IsBronnikov(p)) return {};
        const double b = (p.MagneticCharge / p.Mass) * (p.MagneticCharge / p.Mass);
        const auto shape = [b](const double x)
        {
            const double e = std::exp(-b / x);
            return x - 4.0 * e / (1.0 + e);
        };

        // Minimum: log-spaced samples, then golden section around the best one
        constexpr int kSamples = 2048;
        const double lo = std::max(1e-6 * b, 1e-300);
        const double ratio = std::log(2.0 / lo);
        const auto sample = [&](const int i) { return lo * std::exp(ratio * static_cast<double>(i) / kSamples); };
        int best = 0;
        double bestValue = shape(sample(0));
        for (int i = 1; i <= kSamples; ++i)
        {
            const double value = shape(sample(i));
            if (value < bestValue)
            {
                best = i;
                bestValue = value;
            }
        }
        double a = sample(std::max(best - 1, 0));
        double c = sample(std::min(best + 1, kSamples));
        constexpr double kInvPhi = 0.6180339887498949;
        for (int i = 0; i < 200 && c - a > 1e-16 * c; ++i)
        {
            const double x1 = c - kInvPhi * (c - a);
            const double x2 = a + kInvPhi * (c - a);
            if (shape(x1) < shape(x2)) c = x2;
            else a = x1;
        }
        const double xMin = 0.5 * (a + c);
        if (!(shape(xMin) <= 0.0)) return {};

        // Outer root on [xMin, 2], inner root on (0, xMin], the latter bisected in log x as it can be tiny for small g
        double outerLo = xMin, outerHi = 2.0;
        for (int i = 0; i < 200 && outerHi - outerLo > 1e-16 * outerHi; ++i)
        {
            const double mid = 0.5 * (outerLo + outerHi);
            if (shape(mid) > 0.0) outerHi = mid;
            else outerLo = mid;
        }
        double innerLo = std::max(1e-300, xMin * 1e-12), innerHi = xMin;
        while (shape(innerLo) <= 0.0 && innerLo > 1e-300) innerLo *= 1e-12;
        for (int i = 0; i < 400 && innerHi - innerLo > 1e-16 * innerHi; ++i)
        {
            const double mid = std::sqrt(innerLo * innerHi);
            if (shape(mid) > 0.0) innerLo = mid;
            else innerHi = mid;
        }
        return BronnikovHorizons{.Exists = true, .Outer = 0.5 * (outerLo + outerHi) * p.Mass,
                                 .Inner = 0.5 * (innerLo + innerHi) * p.Mass};
    }

    // M² - a² - Q², written so that it keeps its relative precision for near-extremal holes, where it is tiny.
    // Kerr–Newman only; Bronnikov's horizons have no closed form (SolveBronnikovHorizons).
    [[nodiscard]] inline double HorizonDiscriminant(const KerrNewmanParams& p)
    {
        return (p.Mass - p.SpinParameter) * (p.Mass + p.SpinParameter) - p.Charge * p.Charge;
    }

    [[nodiscard]] inline bool HasHorizon(const KerrNewmanParams& p)
    {
        if (IsBronnikov(p)) return SolveBronnikovHorizons(p).Exists;
        return HorizonDiscriminant(p) >= -1e-12 * p.Mass * p.Mass;
    }

    // Larger root of Δ = 0; 0 without a horizon (naked singularity, or Bronnikov's horizonless regular object).
    [[nodiscard]] inline double OuterHorizonRadius(const KerrNewmanParams& p)
    {
        if (IsBronnikov(p)) return SolveBronnikovHorizons(p).Outer;
        if (!HasHorizon(p)) return 0.0;
        return p.Mass + std::sqrt(std::max(HorizonDiscriminant(p), 0.0));
    }

    [[nodiscard]] inline double InnerHorizonRadius(const KerrNewmanParams& p)
    {
        if (IsBronnikov(p)) return SolveBronnikovHorizons(p).Inner;
        if (!HasHorizon(p)) return 0.0;
        return p.Mass - std::sqrt(std::max(HorizonDiscriminant(p), 0.0));
    }

    // Δ = r² - 2Mr + a² + Q². With a horizon it is evaluated in the factored form (r - r+)(r - r-): the expanded
    // form loses all precision close to the horizon of a near-extremal hole, where Δ is far below its terms.
    // Bronnikov: r² - 2 m(r) r, expanded (it does not factor).
    [[nodiscard]] inline double HorizonDelta(const KerrNewmanParams& p, const double r)
    {
        if (IsBronnikov(p)) return r * r - 2.0 * MassFunction(p, r).M * r;
        if (!HasHorizon(p)) return r * r - 2.0 * p.Mass * r + p.SpinParameter * p.SpinParameter + p.Charge * p.Charge;
        return (r - OuterHorizonRadius(p)) * (r - InnerHorizonRadius(p));
    }

    // Radius inside which the integrators stop a ray: the horizon, or a small numerical radius around a naked
    // singularity or into the regular core of a horizonless Bronnikov object.
    [[nodiscard]] inline double CaptureRadius(const KerrNewmanParams& p)
    {
        if (IsBronnikov(p))
        {
            const auto horizons = SolveBronnikovHorizons(p);
            return horizons.Exists ? horizons.Outer : kRegularCoreRadiusM * p.Mass;
        }
        return HasHorizon(p) ? OuterHorizonRadius(p) : kNakedCaptureRadiusM * p.Mass;
    }

    // Where camera rays end: CaptureRadius, or further out the NED optical boundary (only outside the horizon when
    // Bronnikov's object has none).
    [[nodiscard]] inline double PhotonCaptureRadius(const KerrNewmanParams& p)
    {
        return std::max(CaptureRadius(p), NedOpticalBoundaryRadius(p));
    }

    // Static limit: inside it no observer can stay at rest relative to the distant stars. Bronnikov is static, so it
    // is the horizon.
    [[nodiscard]] inline double ErgosphereRadius(const KerrNewmanParams& p, const double theta)
    {
        if (IsBronnikov(p)) return OuterHorizonRadius(p);
        const double m = p.Mass;
        const double ac = p.SpinParameter * std::cos(theta);
        return m + std::sqrt(std::max((m - ac) * (m + ac) - p.Charge * p.Charge, 0.0));
    }

    struct EquatorialMetric
    {
        double Gtt, Gtphi, Gphiphi;
        double DGtt, DGtphi, DGphiphi; // d/dr
    };

    [[nodiscard]] inline EquatorialMetric EvaluateEquatorialMetric(const KerrNewmanParams& p, const double r)
    {
        // g_tt = -(1 - f) with f = (2 m(r) r - Q²) / r²; m(r) = M for Kerr–Newman
        const auto m = MassFunction(p, r);
        const double a = p.SpinParameter;
        const double q = p.Charge;
        const double f = (2.0 * m.M * r - q * q) / (r * r);
        const double df = 2.0 * m.DM / r + (2.0 * q * q - 2.0 * m.M * r) / (r * r * r);
        return EquatorialMetric{
            .Gtt = -(1.0 - f),
            .Gtphi = -a * f,
            .Gphiphi = r * r + a * a + a * a * f,
            .DGtt = df,
            .DGtphi = -a * df,
            .DGphiphi = 2.0 * r + a * a * df,
        };
    }

    // Prograde orbits co-rotate with the hole (L > 0 for a > 0), retrograde ones counter-rotate.
    enum class OrbitDirection : std::int32_t { Prograde = 0, Retrograde = 1 };

    // Circular equatorial orbits of Kerr (Q = 0) in the closed forms of Bardeen, Press & Teukolsky (1972), eqs.
    // 2.12-2.16, with x = √(r/M) and â = a/M. The combinations that cancel near r = M are factored, using
    // x - 1 and 1 - â computed directly, so the results keep their precision for near-extremal holes, where the ISCO
    // approaches r = M (for â = 1 - 1.3e-14 it lies at 1.00004 M and u^t ≈ 6e4).
    struct KerrCircularOrbit
    {
        double Omega{0.0};       // dφ/dt
        double Denominator{0.0}; // x³ - 3x ± 2â: positive outside the photon orbit
        double Ut{0.0};          // dt/dτ; NaN where Denominator ≤ 0
        double Energy{0.0};      // -u_t
        double AngularMomentum{0.0};
    };

    [[nodiscard]] inline KerrCircularOrbit EvaluateKerrCircularOrbit(const KerrNewmanParams& p, const double r,
                                                                     const OrbitDirection direction)
    {
        const double m = p.Mass;
        const double spin = p.SpinParameter / m;
        const double gap = (m - p.SpinParameter) / m; // 1 - â
        const bool prograde = direction == OrbitDirection::Prograde;
        const double s = prograde ? 1.0 : -1.0;
        const double x = std::sqrt(r / m);
        const double xMinusOne = (r - m) / m / (x + 1.0);
        const double x3 = x * x * x;
        // x³ - 3x ± 2â, x³ - 2x ± â and x² ∓ â
        const double denominator = prograde ? xMinusOne * xMinusOne * (x + 2.0) - 2.0 * gap
                                            : (x + 1.0) * (x + 1.0) * (x - 2.0) + 2.0 * gap;
        const double energyNumerator = prograde ? xMinusOne * (x * x + x - 1.0) - gap
                                                : (x + 1.0) * (x * x - x - 1.0) + gap;
        const double squareMinusSpin = prograde ? xMinusOne * (x + 1.0) + gap : x * x + spin;
        // x⁴ ∓ 2âx + â² = (x² ∓ â)² ± 2âx (x - 1)
        const double angularNumerator = squareMinusSpin * squareMinusSpin + 2.0 * s * spin * x * xMinusOne;
        const double root = x * std::sqrt(x) * std::sqrt(denominator);
        return KerrCircularOrbit{
            .Omega = s / (m * (x3 + s * spin)),
            .Denominator = denominator,
            .Ut = (x3 + s * spin) / root,
            .Energy = energyNumerator / root,
            .AngularMomentum = s * m * angularNumerator / root,
        };
    }

    // Charged holes have no closed forms like these; they take the general path through the equatorial metric.
    [[nodiscard]] inline bool UsesKerrClosedForms(const KerrNewmanParams& p)
    {
        return p.Charge == 0.0 && p.Mass > 0.0 && !IsBronnikov(p);
    }

    // Angular velocity dφ/dt of a circular equatorial geodesic at Boyer–Lindquist radius r.
    // Reduces to ±1 / (r^{3/2} / √M ± a) for Kerr.
    [[nodiscard]] inline double OrbitalFrequency(const KerrNewmanParams& p, const double r, const OrbitDirection direction)
    {
        if (UsesKerrClosedForms(p)) return EvaluateKerrCircularOrbit(p, r, direction).Omega;
        const auto g = EvaluateEquatorialMetric(p, r);
        const double discriminant = g.DGtphi * g.DGtphi - g.DGtt * g.DGphiphi;
        if (discriminant < 0.0 || g.DGphiphi == 0.0) return std::numeric_limits<double>::quiet_NaN();
        const double root = direction == OrbitDirection::Prograde ? std::sqrt(discriminant) : -std::sqrt(discriminant);
        return (-g.DGtphi + root) / g.DGphiphi;
    }

    [[nodiscard]] inline double ProgradeOrbitalFrequency(const KerrNewmanParams& p, const double r)
    {
        return OrbitalFrequency(p, r, OrbitDirection::Prograde);
    }

    // (dτ/dt)² = -(g_tt + 2 g_tφ Ω + g_φφ Ω²) of the circular orbit at r: positive where the orbit is timelike,
    // zero on the photon orbit, negative inside it.
    [[nodiscard]] inline double CircularOrbitNorm(const KerrNewmanParams& p, const double r, const OrbitDirection direction)
    {
        if (UsesKerrClosedForms(p))
        {
            const auto orbit = EvaluateKerrCircularOrbit(p, r, direction);
            if (!(orbit.Denominator > 0.0)) return orbit.Denominator;
            return 1.0 / (orbit.Ut * orbit.Ut);
        }
        const double omega = OrbitalFrequency(p, r, direction);
        if (!std::isfinite(omega)) return std::numeric_limits<double>::quiet_NaN();
        const auto g = EvaluateEquatorialMetric(p, r);
        return -(g.Gtt + 2.0 * g.Gtphi * omega + g.Gphiphi * omega * omega);
    }

    // Specific energy -u_t of the circular orbit at r; +inf where no timelike orbit exists
    // (at or inside the photon orbit).
    [[nodiscard]] inline double CircularOrbitEnergy(const KerrNewmanParams& p, const double r,
                                                    const OrbitDirection direction = OrbitDirection::Prograde)
    {
        if (UsesKerrClosedForms(p))
        {
            const auto orbit = EvaluateKerrCircularOrbit(p, r, direction);
            return orbit.Denominator > 0.0 ? orbit.Energy : std::numeric_limits<double>::infinity();
        }
        const double norm = CircularOrbitNorm(p, r, direction);
        if (!(norm > 0.0)) return std::numeric_limits<double>::infinity();
        const double omega = OrbitalFrequency(p, r, direction);
        const auto g = EvaluateEquatorialMetric(p, r);
        return -(g.Gtt + g.Gtphi * omega) / std::sqrt(norm);
    }

    // Innermost stable circular orbit: the minimum of the circular-orbit energy E(r). Kerr uses the closed form of
    // Bardeen, Press & Teukolsky (1972), eq. 2.21; with charge there is none, so E(r) is found numerically by walking
    // inwards from 12 M while E keeps falling. Without a horizon the walk also stops where E turns non-positive
    // or undefined (the orbit branch ends there) and the last good sample is returned.
    [[nodiscard]] inline double IscoRadius(const KerrNewmanParams& p, const OrbitDirection direction)
    {
        if (p.Mass <= 0.0) return 0.0;
        if (UsesKerrClosedForms(p))
        {
            const double spin = p.SpinParameter / p.Mass;
            const double gap = (p.Mass - p.SpinParameter) / p.Mass;
            // 1 - â² = (1 - â)(1 + â)
            const double z1 = 1.0 + std::cbrt(gap * (1.0 + spin)) * (std::cbrt(1.0 + spin) + std::cbrt(gap));
            const double z2 = std::sqrt(3.0 * spin * spin + z1 * z1);
            const double root = std::sqrt((3.0 - z1) * (3.0 + z1 + 2.0 * z2));
            return p.Mass * (3.0 + z2 + (direction == OrbitDirection::Prograde ? -root : root));
        }

        const double rLow = CaptureRadius(p) * (1.0 + 1e-6);
        const double rHigh = 12.0 * p.Mass;
        constexpr int kSamples = 4096;
        const double step = (rHigh - rLow) / kSamples;
        const auto radius = [&](const int i) { return rLow + step * static_cast<double>(i); };

        int best = kSamples;
        double bestEnergy = CircularOrbitEnergy(p, rHigh, direction);
        if (!std::isfinite(bestEnergy)) return 6.0 * p.Mass;
        bool minimum = false;
        for (int i = kSamples - 1; i >= 0; --i)
        {
            const double energy = CircularOrbitEnergy(p, radius(i), direction);
            if (!std::isfinite(energy) || energy <= 0.0) break;
            if (energy > bestEnergy)
            {
                minimum = true;
                break;
            }
            best = i;
            bestEnergy = energy;
        }
        if (!minimum) return radius(best);

        double lo = radius(std::max(best - 1, 0));
        double hi = radius(std::min(best + 1, kSamples));
        constexpr double kInvPhi = 0.6180339887498949;
        for (int i = 0; i < 100; ++i)
        {
            const double x1 = hi - kInvPhi * (hi - lo);
            const double x2 = lo + kInvPhi * (hi - lo);
            if (CircularOrbitEnergy(p, x1, direction) < CircularOrbitEnergy(p, x2, direction)) hi = x2;
            else lo = x1;
        }
        return 0.5 * (lo + hi);
    }

    [[nodiscard]] inline double ProgradeIscoRadius(const KerrNewmanParams& p)
    {
        return IscoRadius(p, OrbitDirection::Prograde);
    }

    // Specific angular momentum u_phi of the circular orbit at r.
    [[nodiscard]] inline double CircularOrbitAngularMomentum(const KerrNewmanParams& p, const double r,
                                                             const OrbitDirection direction = OrbitDirection::Prograde)
    {
        if (UsesKerrClosedForms(p))
        {
            const auto orbit = EvaluateKerrCircularOrbit(p, r, direction);
            return orbit.Denominator > 0.0 ? orbit.AngularMomentum : std::numeric_limits<double>::quiet_NaN();
        }
        const double norm = CircularOrbitNorm(p, r, direction);
        if (!(norm > 0.0)) return std::numeric_limits<double>::quiet_NaN();
        const double omega = OrbitalFrequency(p, r, direction);
        const auto g = EvaluateEquatorialMetric(p, r);
        return (g.Gtphi + g.Gphiphi * omega) / std::sqrt(norm);
    }

    // Bisection for the boundary of a predicate that is false at lo and true at hi.
    [[nodiscard]] inline double BisectBoundary(double lo, double hi, const std::function<bool(double)>& isAbove)
    {
        for (int i = 0; i < 200 && hi - lo > 1e-15 * hi; ++i)
        {
            const double mid = 0.5 * (lo + hi);
            if (isAbove(mid)) hi = mid;
            else lo = mid;
        }
        return 0.5 * (lo + hi);
    }

    // Outermost circular light ring of a static hole (a = 0): the outermost maximum of W(r) = f h / r², with h the
    // NED factor when light follows the effective metric (UsesNedOptics) and 1 otherwise. A photon of impact parameter
    // b = L / E turns where 1 / b² = W, so b_c = 1 / √W there is the radius of the shadow seen from far away.
    // Found walking inwards from 12 M, so the inner (stable) light ring a horizonless Bronnikov object may have is not
    // reported. NaN where there is none.
    struct LightRing
    {
        double Radius{std::numeric_limits<double>::quiet_NaN()};
        double ImpactParameter{std::numeric_limits<double>::quiet_NaN()};
    };

    [[nodiscard]] inline LightRing StaticLightRing(const KerrNewmanParams& p)
    {
        if (p.Mass <= 0.0) return {};
        const auto w = [&](const double r) { return StaticLapse(p, r).F * NedAngularFactor(p, r).H / (r * r); };
        const double top = 12.0 * p.Mass;
        const double floor = std::max(PhotonCaptureRadius(p), 1e-3 * p.Mass) * (1.0 + 1e-9);
        constexpr int kSamples = 8192;
        const auto radius = [&](const int i) { return top * std::pow(floor / top, static_cast<double>(i) / kSamples); };
        double previous = w(radius(0));
        for (int i = 1; i <= kSamples; ++i)
        {
            const double value = w(radius(i));
            if (value < previous && i >= 2)
            {
                double lo = radius(i);
                double hi = radius(i - 2);
                constexpr double kInvPhi = 0.6180339887498949;
                for (int k = 0; k < 200 && hi - lo > 1e-15 * hi; ++k)
                {
                    const double x1 = hi - kInvPhi * (hi - lo);
                    const double x2 = lo + kInvPhi * (hi - lo);
                    if (w(x1) > w(x2)) hi = x2;
                    else lo = x1;
                }
                const double r = 0.5 * (lo + hi);
                const double peak = w(r);
                if (!(peak > 0.0)) return {};
                return LightRing{.Radius = r, .ImpactParameter = 1.0 / std::sqrt(peak)};
            }
            previous = value;
        }
        return {};
    }

    // Circular photon orbit in the equatorial plane: where circular orbits stop being timelike. Every circular
    // orbit further out is timelike, every one further in (down to the horizon) is spacelike.
    // Kerr: 2M (1 + cos(2/3 arccos(∓a/M))) (BPT eq. 2.18); Reissner–Nordström: (3M + √(9M² − 8Q²)) / 2.
    [[nodiscard]] inline double PhotonOrbitRadius(const KerrNewmanParams& p, const OrbitDirection direction)
    {
        if (p.Mass <= 0.0) return 0.0;
        if (UsesKerrClosedForms(p))
        {
            const double spin = p.SpinParameter / p.Mass;
            const double sign = direction == OrbitDirection::Prograde ? -1.0 : 1.0;
            return 2.0 * p.Mass * (1.0 + std::cos(2.0 / 3.0 * std::acos(sign * spin)));
        }
        if (IsBronnikov(p))
        {
            // Orbits of the metric, whatever light does; there are none once the hole is far enough past extremal
            auto metricOnly = p;
            metricOnly.NedPhotons = false;
            return StaticLightRing(metricOnly).Radius;
        }
        return BisectBoundary(CaptureRadius(p), 12.0 * p.Mass,
                              [&](const double r) { return CircularOrbitNorm(p, r, direction) > 0.0; });
    }

    // Marginally bound circular orbit, E = 1: a particle falling in from rest at infinity can reach it but no
    // closer without being captured. Kerr: 2M ∓ a + 2 √M √(M ∓ a) (BPT eq. 2.19).
    [[nodiscard]] inline double MarginallyBoundRadius(const KerrNewmanParams& p, const OrbitDirection direction)
    {
        if (p.Mass <= 0.0) return 0.0;
        if (UsesKerrClosedForms(p))
        {
            const double a = direction == OrbitDirection::Prograde ? p.SpinParameter : -p.SpinParameter;
            return 2.0 * p.Mass - a + 2.0 * std::sqrt(p.Mass) * std::sqrt(p.Mass - a);
        }
        return BisectBoundary(PhotonOrbitRadius(p, direction), IscoRadius(p, direction),
                              [&](const double r) { return CircularOrbitEnergy(p, r, direction) < 1.0; });
    }

    // Fraction of rest-mass energy radiated by gas spiralling down to the ISCO: 1 - E_isco.
    [[nodiscard]] inline double RadiativeEfficiency(const KerrNewmanParams& p)
    {
        if (p.Mass <= 0.0) return 0.0;
        return 1.0 - CircularOrbitEnergy(p, ProgradeIscoRadius(p));
    }

    // Page & Thorne (1974) flux of a geometrically thin, optically thick disk with zero torque at the ISCO,
    // for unit accretion rate: F = -Omega_,r / (4 pi sqrt(-g) (E - Omega L)^2) * Integral_{r_isco}^{r} (E - Omega L) L_,r dr
    // with sqrt(-g) = r, the equatorial (t, r, phi) determinant of the Kerr–Newman family in Boyer–Lindquist
    // coordinates. Evaluated on `radii` (ascending, first >= ISCO); geometric units of p.
    [[nodiscard]] inline std::vector<double> PageThorneFlux(const KerrNewmanParams& p, const std::span<const double> radii)
    {
        std::vector<double> flux(radii.size(), 0.0);
        if (radii.empty() || p.Mass <= 0.0) return flux;

        const double rIsco = ProgradeIscoRadius(p);
        const auto derivative = [&](const auto& f, const double r)
        {
            const double h = 1e-5 * r;
            return (f(r + h) - f(r - h)) / (2.0 * h);
        };
        const auto omega = [&](const double r) { return ProgradeOrbitalFrequency(p, r); };
        const auto angularMomentum = [&](const double r) { return CircularOrbitAngularMomentum(p, r); };
        const auto integrand = [&](const double r)
        {
            return (CircularOrbitEnergy(p, r) - omega(r) * angularMomentum(r)) * derivative(angularMomentum, r);
        };

        // Integrate with Simpson's rule in u = ln r between consecutive radii, starting at the ISCO; the panel count
        // grows with the gap so sparse or far-out radii stay accurate.
        const auto integrandLog = [&](const double u) { const double r = std::exp(u); return integrand(r) * r; };
        double integral = 0.0;
        double previous = rIsco;
        for (std::size_t i = 0; i < radii.size(); ++i)
        {
            const double r = std::max(radii[i], rIsco);
            if (r > previous)
            {
                const double u0 = std::log(previous);
                const double u1 = std::log(r);
                const int panels = 2 * std::max(8, static_cast<int>(std::ceil(64.0 * (u1 - u0))));
                const double h = (u1 - u0) / panels;
                double sum = integrandLog(u0) + integrandLog(u1);
                for (int k = 1; k < panels; ++k) sum += integrandLog(u0 + k * h) * (k % 2 ? 4.0 : 2.0);
                integral += sum * h / 3.0;
            }
            previous = r;

            const double energyMinusOmegaL = CircularOrbitEnergy(p, r) - omega(r) * angularMomentum(r);
            const double value = -derivative(omega, r) / (4.0 * std::numbers::pi * r * energyMinusOmegaL * energyMinusOmegaL) * integral;
            flux[i] = std::isfinite(value) ? std::max(value, 0.0) : 0.0;
        }
        return flux;
    }

    constexpr int kDiskProfileSamples = 64;

    // Radial temperature profile of the disk for the shaders: kDiskProfileSamples samples of T / PeakTemperature,
    // logarithmically spaced between InnerRadius (the ISCO) and OuterRadius.
    struct DiskProfile
    {
        double PeakTemperature{0.0}; // K, in the rest frame of the gas
        // K: the hottest gas as a distant face-on observer sees it, max T(r) / u^t(r) (the redshift of photons with
        // zero angular momentum). Unlike the rest-frame peak it barely depends on spin, which keeps it out of the
        // deep, strongly redshifted throat of a near-extremal hole.
        double ObservedPeakTemperature{0.0};
        double InnerRadius{0.0};     // geometric units of the KerrNewmanParams
        double OuterRadius{0.0};
        std::array<float, kDiskProfileSamples> Temperature{};
    };

    // T = (F / sigma)^(1/4) with F = Mdot c^6 / (G^2 M^2) * F_dimensionless(r / M) and
    // Mdot = eddingtonRatio * L_Edd / (eta c^2), L_Edd = 4 pi G M m_p c / sigma_T.
    [[nodiscard]] inline DiskProfile BuildDiskProfile(const KerrNewmanParams& p, const double massSolar,
                                                      const double eddingtonRatio, const double outerRadius)
    {
        DiskProfile profile;
        if (p.Mass <= 0.0 || massSolar <= 0.0) return profile;

        using namespace GPP::Units;
        constexpr double kG = kGravitationalConstant;
        constexpr double kC = kSpeedOfLight;

        // Shape in units of M (dimensionless), scaled back to the caller's units at the end.
        const KerrNewmanParams unit{.Mass = 1.0, .SpinParameter = p.SpinParameter / p.Mass, .Charge = p.Charge / p.Mass,
                                    .MagneticCharge = p.MagneticCharge / p.Mass, .NedPhotons = p.NedPhotons};
        const double rIn = ProgradeIscoRadius(unit);
        const double rOut = std::max(outerRadius / p.Mass, rIn * 1.01);
        std::array<double, kDiskProfileSamples> radii{};
        for (int i = 0; i < kDiskProfileSamples; ++i)
        {
            radii[static_cast<std::size_t>(i)] = rIn * std::pow(rOut / rIn, static_cast<double>(i) / (kDiskProfileSamples - 1));
        }
        const auto flux = PageThorneFlux(unit, radii);

        const double massKg = massSolar * kSolarMass;
        const double eddingtonLuminosity = 4.0 * std::numbers::pi * kG * massKg * kProtonMass * kC / kThomsonCrossSection;
        const double efficiency = std::max(RadiativeEfficiency(unit), 1e-3);
        const double accretionRate = std::max(eddingtonRatio, 0.0) * eddingtonLuminosity / (efficiency * kC * kC);
        const double fluxScale = accretionRate * std::pow(kC, 6) / (kG * kG * massKg * massKg);

        double peak = 0.0;
        double observedPeak = 0.0;
        std::array<double, kDiskProfileSamples> temperature{};
        for (int i = 0; i < kDiskProfileSamples; ++i)
        {
            const auto index = static_cast<std::size_t>(i);
            temperature[index] = std::pow(fluxScale * flux[index] / kStefanBoltzmann, 0.25);
            peak = std::max(peak, temperature[index]);
            const double norm = CircularOrbitNorm(unit, radii[index], OrbitDirection::Prograde);
            if (norm > 0.0) observedPeak = std::max(observedPeak, temperature[index] * std::sqrt(norm));
        }

        profile.PeakTemperature = peak;
        profile.ObservedPeakTemperature = observedPeak;
        profile.InnerRadius = rIn * p.Mass;
        profile.OuterRadius = rOut * p.Mass;
        for (int i = 0; i < kDiskProfileSamples; ++i)
        {
            const auto index = static_cast<std::size_t>(i);
            profile.Temperature[index] = peak > 0.0 ? static_cast<float>(temperature[index] / peak) : 0.0f;
        }
        return profile;
    }

    // Disk exposure: the shaders scale disk brightness as (g T / reference)⁴. The reference is the observed peak
    // (DiskProfile::ObservedPeakTemperature), scaled so that a Schwarzschild disk keeps the brightness it had when the
    // reference was the rest-frame peak. With the rest-frame peak, a spinning disk was exposed for gas hidden deep in
    // its redshifted throat and looked far too dim (about 40x at a = 0.998, 200x near-extremal).
    // See docs/notes/near_extremal.md.
    [[nodiscard]] inline double SchwarzschildObservedPeakRatio()
    {
        static const double ratio = []
        {
            const auto profile = BuildDiskProfile({.Mass = 1.0}, 1.0, 0.1, 20.0);
            return profile.PeakTemperature > 0.0 ? profile.ObservedPeakTemperature / profile.PeakTemperature : 1.0;
        }();
        return ratio;
    }

    [[nodiscard]] inline double VisibleBandIntensity(const double temperature)
    {
        constexpr double kHcOverKLambda = 26159.6; // K, 550 nm
        const double x = std::min(kHcOverKLambda / std::max(temperature, 1.0), 80.0);
        return 1.0 / std::expm1(x);
    }

    [[nodiscard]] inline double DiskExposureReference(const DiskProfile& profile)
    {
        if (!(profile.ObservedPeakTemperature > 0.0)) return profile.PeakTemperature;
        return profile.ObservedPeakTemperature / SchwarzschildObservedPeakRatio();
    }
}
