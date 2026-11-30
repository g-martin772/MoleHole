export module MoleHole:Physics.Wormhole;

import std;

// The traversable "Dneg" wormhole of Interstellar (James, von Tunzelmann, Franklin & Thorne, "Visualizing Interstellar's
// Wormhole", Am. J. Phys. 83, 486 (2015), eqs. 5-7): ds² = -dt² + dℓ² + r(ℓ)² dΩ², with ℓ the proper radial distance
// through the wormhole (ℓ > 0 on this side, ℓ < 0 on the other, no coordinate singularity at the throat ℓ = 0) and
//   r = ρ                                              for |ℓ| <= a (a cylinder of length 2a),
//   r = ρ + M (x arctan x - ½ ln(1 + x²)),  x = 2 (|ℓ| - a) / (π M)   outside.
// ρ is the throat radius, 2a the length of the interior and M the mass parameter, which sets the lensing width
// W = 1.42953 M. g_tt = -1 everywhere: no gravitational redshift between the two sides, and a particle at rest stays
// at rest. Geodesics are planar (spherical symmetry) and are integrated in their orbital plane.
// Lengths are in any unit, the same for every parameter (the renderer uses render units, the tests the throat radius).
// Background and sources: docs/notes/wormhole.md
export namespace MoleHole
{
    // W / M of the paper (Sec. IV): the lensing width in terms of the mass parameter.
    constexpr double kWormholeLensingWidthPerMass = 1.42953;
    // The integration region is a ball around the mouth of this many throat radii plus lensing widths (beyond it rays
    // travel straight; the deflection there is below 0.1°), see WormholeIntegrationRadius.
    constexpr double kWormholeIntegrationThroats = 25.0;
    constexpr double kWormholeIntegrationWidths = 40.0;
    // Affine step of the ray integrator (WormholeStep): this fraction of the distance over which r(ℓ) bends, the
    // distance past the cylinder plus M, but at most kWormholeStepAngle of swept angle per step.
    constexpr double kWormholeStepFraction = 0.1;
    constexpr double kWormholeStepAngle = 0.03;
    constexpr int kWormholeMaxSteps = 4000;

    struct WormholeParams
    {
        double ThroatRadius{1.0}; // ρ
        double HalfLength{0.0};   // a: the interior cylinder is 2a long
        double Mass{0.0};         // M = W / 1.42953
    };

    // From the paper's parameters: throat radius ρ, interior length 2a and lensing width W.
    [[nodiscard]] inline WormholeParams MakeWormholeParams(const double throatRadius, const double length, const double lensingWidth)
    {
        return WormholeParams{.ThroatRadius = std::max(throatRadius, 0.0), .HalfLength = 0.5 * std::max(length, 0.0),
                              .Mass = std::max(lensingWidth, 0.0) / kWormholeLensingWidthPerMass};
    }

    [[nodiscard]] inline double LensingWidth(const WormholeParams& p) { return p.Mass * kWormholeLensingWidthPerMass; }

    // Areal radius r(ℓ) and its first two derivatives.
    struct WormholeShape
    {
        double R{0.0}, DR{0.0}, D2R{0.0};
    };

    [[nodiscard]] inline WormholeShape WormholeRadius(const WormholeParams& p, const double ell)
    {
        const double outside = std::abs(ell) - p.HalfLength;
        const double sign = ell < 0.0 ? -1.0 : 1.0;
        if (outside <= 0.0) return {p.ThroatRadius, 0.0, 0.0};
        // M → 0: r grows like ρ + |ℓ| - a, two flat spaces glued along the cylinder
        if (!(p.Mass > 0.0)) return {p.ThroatRadius + outside, sign, 0.0};
        const double x = 2.0 * outside / (std::numbers::pi * p.Mass);
        return WormholeShape{
            .R = p.ThroatRadius + p.Mass * (x * std::atan(x) - 0.5 * std::log1p(x * x)),
            .DR = sign * 2.0 / std::numbers::pi * std::atan(x),
            .D2R = 4.0 / (std::numbers::pi * std::numbers::pi * p.Mass) / (1.0 + x * x),
        };
    }

    // |ℓ| at which r(ℓ) = r on the outside (r is monotonic there); a for r <= ρ.
    [[nodiscard]] inline double WormholeEllOfRadius(const WormholeParams& p, const double r)
    {
        if (!(r > p.ThroatRadius)) return p.HalfLength;
        // r(ℓ) >= ρ + |ℓ| - a - M (1 + ln x) grows almost linearly; bracket and bisect
        double lo = p.HalfLength;
        double hi = p.HalfLength + (r - p.ThroatRadius) + 4.0 * p.Mass * (1.0 + std::log1p(r / std::max(p.Mass, 1e-300))) + 1.0;
        while (WormholeRadius(p, hi).R < r) hi = 2.0 * hi + 1.0;
        for (int i = 0; i < 200 && hi - lo > 1e-15 * hi; ++i)
        {
            const double mid = 0.5 * (lo + hi);
            if (WormholeRadius(p, mid).R < r) lo = mid;
            else hi = mid;
        }
        return 0.5 * (lo + hi);
    }

    [[nodiscard]] inline double WormholeIntegrationRadius(const WormholeParams& p)
    {
        return kWormholeIntegrationThroats * p.ThroatRadius + p.HalfLength + kWormholeIntegrationWidths * LensingWidth(p);
    }

    // Embedding of the equatorial plane in flat 3D space (the paper's Fig. 3): a surface of revolution of radius r(ℓ)
    // and height z(ℓ) = ∫₀^ℓ √(1 - r'²) dℓ. Inside the cylinder z = ℓ.
    [[nodiscard]] inline double EmbeddingHeight(const WormholeParams& p, const double ell)
    {
        const double sign = ell < 0.0 ? -1.0 : 1.0;
        const double span = std::abs(ell);
        if (span <= p.HalfLength) return ell;
        const double outside = span - p.HalfLength;
        const auto slope = [&](const double l) { const double dr = WormholeRadius(p, l).DR; return std::sqrt(std::max(1.0 - dr * dr, 0.0)); };
        constexpr int kPanels = 256;
        const double h = outside / kPanels;
        double sum = slope(p.HalfLength) + slope(span);
        for (int i = 1; i < kPanels; ++i) sum += slope(p.HalfLength + h * i) * (i % 2 ? 4.0 : 2.0);
        return sign * (p.HalfLength + sum * h / 3.0);
    }

    // ---- The world around a mouth ------------------------------------------------------------------------------------
    // Around a mouth the scene is flat space with the ball of radius R (WormholeIntegrationRadius) replaced by the
    // wormhole: a point at distance d ∈ [ρ, R] from the mouth's centre has ℓ = ℓ_R (d - ρ) / (R - ρ), with ℓ_R the
    // proper distance at which r(ℓ) = R. The sphere d = ρ is the throat; inside it is the other side. Beyond R, ℓ and d
    // grow together. The map is continuous, so a camera flying in moves smoothly through the throat.
    [[nodiscard]] inline double MouthEllAtRadius(const WormholeParams& p) { return WormholeEllOfRadius(p, WormholeIntegrationRadius(p)); }

    [[nodiscard]] inline double WorldDistanceOfEll(const WormholeParams& p, const double ellR, const double ell)
    {
        const double radius = WormholeIntegrationRadius(p);
        const double span = std::abs(ell);
        if (span >= ellR) return radius + (span - ellR);
        return p.ThroatRadius + (radius - p.ThroatRadius) * span / ellR;
    }

    [[nodiscard]] inline double EllOfWorldDistance(const WormholeParams& p, const double ellR, const double distance)
    {
        const double radius = WormholeIntegrationRadius(p);
        if (distance >= radius) return ellR + (distance - radius);
        return ellR * (distance - p.ThroatRadius) / (radius - p.ThroatRadius);
    }

    // ---- Geodesics -----------------------------------------------------------------------------------------------------
    // In the orbital plane with angle φ, conserved energy E = -p_t and angular momentum B = p_φ:
    //   H = ½ (-E² + p_ℓ² + B² / r²),  dℓ/dλ = p_ℓ,  dp_ℓ/dλ = B² r' / r³,  dφ/dλ = B / r²,  dt/dλ = E.
    // H = 0 for light (E = 1: λ is the distance a local observer sees it travel), -½ for a particle (λ = proper time).
    struct WormholeOrbit
    {
        double Ell{0.0};
        double Phi{0.0};
        double PEll{0.0};
        double B{0.0};
        double E{1.0};
        double T{0.0};      // coordinate time = proper time of the static observers
        double Lambda{0.0};
    };

    [[nodiscard]] inline double WormholeHamiltonian(const WormholeParams& p, const WormholeOrbit& o)
    {
        const double r = WormholeRadius(p, o.Ell).R;
        return 0.5 * (-o.E * o.E + o.PEll * o.PEll + o.B * o.B / (r * r));
    }

    // Launch with unit direction (radial, tangential >= 0) and speed (1 for light) in the static observer's frame at ℓ.
    // The radial component is along +ℓ (away from the throat on this side).
    [[nodiscard]] inline WormholeOrbit LaunchWormholeOrbit(const WormholeParams& p, const double ell, const double radial,
                                                           const double tangential, const double speed = 1.0)
    {
        const double r = WormholeRadius(p, ell).R;
        const double gamma = speed < 1.0 ? 1.0 / std::sqrt(1.0 - speed * speed) : 1.0;
        const double momentum = speed < 1.0 ? gamma * speed : 1.0;
        return WormholeOrbit{.Ell = ell, .PEll = momentum * radial, .B = momentum * r * tangential, .E = gamma};
    }

    struct WormholeOrbitRate
    {
        double DEll, DPEll, DPhi, DT;
    };

    [[nodiscard]] inline WormholeOrbitRate WormholeDerivative(const WormholeParams& p, const double ell, const double pEll,
                                                              const double b, const double e)
    {
        const auto shape = WormholeRadius(p, ell);
        const double r2 = shape.R * shape.R;
        return {pEll, b * b * shape.DR / (r2 * shape.R), b / r2, e};
    }

    // One classical RK4 step of size h (the GPU tracer's step, shaders/wormhole.glsl).
    inline void StepWormholeOrbit(const WormholeParams& p, WormholeOrbit& o, const double h)
    {
        const auto k1 = WormholeDerivative(p, o.Ell, o.PEll, o.B, o.E);
        const auto k2 = WormholeDerivative(p, o.Ell + 0.5 * h * k1.DEll, o.PEll + 0.5 * h * k1.DPEll, o.B, o.E);
        const auto k3 = WormholeDerivative(p, o.Ell + 0.5 * h * k2.DEll, o.PEll + 0.5 * h * k2.DPEll, o.B, o.E);
        const auto k4 = WormholeDerivative(p, o.Ell + h * k3.DEll, o.PEll + h * k3.DPEll, o.B, o.E);
        o.Ell += h / 6.0 * (k1.DEll + 2.0 * k2.DEll + 2.0 * k3.DEll + k4.DEll);
        o.PEll += h / 6.0 * (k1.DPEll + 2.0 * k2.DPEll + 2.0 * k3.DPEll + k4.DPEll);
        o.Phi += h / 6.0 * (k1.DPhi + 2.0 * k2.DPhi + 2.0 * k3.DPhi + k4.DPhi);
        o.T += h / 6.0 * (k1.DT + 2.0 * k2.DT + 2.0 * k3.DT + k4.DT);
        o.Lambda += h;
    }

    // r(ℓ) changes on the scale |ℓ| - a + M (the arctan bends over M past the cylinder, then grows linearly), and the
    // angle per step is B h / r². The 1 % of ρ keeps the step finite for M = 0. Rays far out or crossing radially take
    // long steps; rays winding near the throat are limited by the angle.
    [[nodiscard]] inline double WormholeStep(const WormholeParams& p, const double ell, const double r, const double b)
    {
        const double scale = std::max(std::abs(ell) - p.HalfLength, 0.0) + p.Mass + 0.01 * p.ThroatRadius;
        return std::min(kWormholeStepFraction * scale, kWormholeStepAngle * r * r / std::max(std::abs(b), 1e-30 * r));
    }

    enum class WormholeRayFate : std::int32_t { ThisSide = 0, OtherSide = 1, StepLimit = 2 };

    // Integrates until the orbit leaves the ball |ℓ| < ellLimit moving outwards (or runs out of steps). The step is
    // WormholeStep times `stepScale`. `onStep(orbit)` is called after every step.
    template <typename OnStep>
    [[nodiscard]] WormholeRayFate TraceWormholeOrbit(const WormholeParams& p, WormholeOrbit& o, const double ellLimit,
                                                     OnStep&& onStep, const double stepScale = 1.0,
                                                     const int maxSteps = kWormholeMaxSteps)
    {
        for (int i = 0; i < maxSteps; ++i)
        {
            if (std::abs(o.Ell) >= ellLimit && o.Ell * o.PEll >= 0.0) return o.Ell > 0.0 ? WormholeRayFate::ThisSide : WormholeRayFate::OtherSide;
            const double h = stepScale * WormholeStep(p, o.Ell, WormholeRadius(p, o.Ell).R, o.B);
            StepWormholeOrbit(p, o, h);
            onStep(o);
        }
        return WormholeRayFate::StepLimit;
    }

    [[nodiscard]] inline WormholeRayFate TraceWormholeOrbit(const WormholeParams& p, WormholeOrbit& o, const double ellLimit,
                                                            const double stepScale = 1.0)
    {
        return TraceWormholeOrbit(p, o, ellLimit, [](const WormholeOrbit&) {}, stepScale);
    }

    // Seen from the static observer at ℓ, the other side fills a disc of angular radius asin(ρ / r(ℓ)) around the
    // direction of the throat: exactly the rays with B < ρ cross (B / r(ℓ) = sin of their angle to the inward radial),
    // the throat being the maximum of the potential B² / r². This is what the paper's figures show for several ρ.
    [[nodiscard]] inline double OtherSideAngularRadius(const WormholeParams& p, const double ell)
    {
        return std::asin(std::clamp(p.ThroatRadius / WormholeRadius(p, ell).R, 0.0, 1.0));
    }

    // ---- Crossing the throat -----------------------------------------------------------------------------------------
    // Both mouths share ℓ and the angles (θ, φ). In the local frame of each mouth (its Transform), a direction n on
    // this side is the direction Mirror n on the other: the reflection keeps the identification orientation-preserving,
    // as the outward radial direction flips between the two sides (Householder in n). A vector v at n maps to
    // Mirror (v - 2 (v·n) n): its radial part flips (inward here is outward there), its tangential part carries over.
    // That map is a proper rotation, so a camera keeps its handedness.
    using WormholeVector = std::array<double, 3>;

    [[nodiscard]] inline WormholeVector WormholeMirror(const WormholeVector& v) { return {v[0], v[1], -v[2]}; }

    [[nodiscard]] inline WormholeVector CrossThroatDirection(const WormholeVector& n) { return WormholeMirror(n); }

    [[nodiscard]] inline WormholeVector CrossThroatVector(const WormholeVector& v, const WormholeVector& n)
    {
        const double radial = v[0] * n[0] + v[1] * n[1] + v[2] * n[2];
        return WormholeMirror({v[0] - 2.0 * radial * n[0], v[1] - 2.0 * radial * n[1], v[2] - 2.0 * radial * n[2]});
    }
}
