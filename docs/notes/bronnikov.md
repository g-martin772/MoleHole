# Bronnikov's regular magnetic black hole

These notes explain how MoleHole models Bronnikov's black hole and the light around it: the metric, its horizons,
the effective metric light follows in nonlinear electrodynamics (NED), and where the renderer has to make a choice.

Code: `src/rendering/metric.cppm` (`MassFunction`, `SolveBronnikovHorizons`, `NedAngularFactor`, `StaticLightRing`),
`src/physics/geodesic.cppm`, `src/physics/tidal.cppm` (`StaticFrameRiemann`), `shaders/kerr.glsl`
(`bronnikovMass`, `nedFactor`, `launchPhoton`). Tests: `tests/unit/physics/bronnikov_tests.cpp`. Scene:
`templates/bronnikov.yaml`.

Units are geometrized (G = c = 1). Lengths are in units of the mass M.

---

## 1. Using it

A black hole's **Charge theory** (`ChargeTheory` in YAML) says what its charge q* is:

| Charge theory | q* is | Metric |
|---|---|---|
| `Maxwell` (default) | an electric charge | Kerr–Newman family |
| `Bronnikov` | a magnetic monopole charge in Bronnikov's NED | Bronnikov's regular black hole |

`spacetime.solution` still decides which parameters the renderer keeps. A Bronnikov hole is Bronnikov's metric under
the charged solutions (`ReissnerNordstrom`, `KerrNewman`) and Schwarzschild under the others. Spin never enters it:
there is no exact rotating solution (rotating versions made with the Newman–Janis algorithm do not solve the field
equations), so the inspector says "spin ignored". The physical metric of the hole (`BlackHoleMetric`, which geodesic
bodies, readouts and tidal forces use) is Bronnikov's whenever the charge theory is.

`spacetime.ned_photons` (default on) decides how light propagates, see §4. Turning it off draws null geodesics of the
metric instead, for comparison (e.g. `--set compare.overrides=spacetime.ned_photons=false`).

## 2. The metric

Bronnikov (2001) couples gravity to the Lagrangian L(F) = F sech²(a (F/2)^¼), F = F_μν F^μν, with a purely magnetic
field F_θφ = q sinθ, so F = 2q²/r⁴. The solution is static and spherically symmetric,

    ds² = -f dt² + dr²/f + r² dΩ²,   f(r) = 1 - 2 m(r)/r,   m(r) = M (1 - tanh(q²/(2Mr))),

where a = q^{3/2}/(2M) makes m(∞) = M. Far away it is Reissner–Nordström (m ≈ M - q²/2r); in the core m falls off as
exp(-q²/Mr), so the centre is regular (de Sitter-like), not a singularity.

The renderer writes it as Kerr–Newman with a = Q = 0 and M replaced by m(r) in Δ = r² - 2 m(r) r. Every Carter-form
expression (Hamiltonian, ZAMO, launch, redshift) then carries over unchanged, with dΔ/dr = 2r - 2m - 2r m'.
With s = q²/(2Mr) and e = exp(-2s), 1 - tanh s = 2e/(1+e) and sech² s = 4e/(1+e)², which keep their precision in the
core, where they are exponentially small:

    m = 2Me/(1+e),   m' = M s sech²s / r,   m'' = -2 M s sech²s (1 - s tanh s) / r².

GLSL has no double-precision `exp`, so `shaders/real.glsl` adds `rexp` (range reduction by ln 2, Taylor series,
`ldexp`) for `transport.gpu_precision = f64`.

## 3. Horizons

r f(r) = r - 4Me/(1+e) has no closed-form roots. `SolveBronnikovHorizons` finds its single minimum (log-spaced
samples, then golden section) and, where it is negative, bisects the outer root on [r_min, 2M] and the inner one on
(0, r_min] in log r, because the inner horizon is tiny for small q (r₋ ≈ q²/ln(4M/r₋)).

| q/M | r₋/M | r₊/M |
|---|---|---|
| 0.5 | 0.05966 | 1.86624 |
| 0.8 | 0.22813 | 1.60690 |
| 1.0 | 0.53572 | 1.22771 |
| 1.0553948 (extremal) | 0.87125 | 0.87125 |

Above q = 1.0553948 M (`kBronnikovExtremalCharge`) there is no horizon. Unlike a naked singularity, this is a
regular object: timelike and null geodesics pass through the core. The integrators stop only rays aimed at the
centre to within `kRegularCoreRadiusM` = 10⁻³ M, where spherical coordinates are singular. The viewport warns about it.

## 4. Light in nonlinear electrodynamics

In NED, light does not follow null geodesics of g. Its wave fronts follow the effective metric (Novello et al. 2000)

    g_eff^μν = L_F g^μν - 4 L_FF F^μ_α F^αν.

For a radial magnetic field, F^μ_α F^αν = -(F/2) g^μν on the angular block and zero elsewhere, so

    g_eff^μν ∝ g^μν on (t, r),   h g^μν on (θ, φ),   h = Φ/L_F = 1 + 2F L_FF/L_F.

An overall factor does not change null curves. For Bronnikov's L(F), with s = q²/(2Mr) (the same s as in m(r)) and
T = tanh s,

    h = 1 + s (3 s T² - s - 5 T) / (2 (2 - s T)),

which is 1 - 3s²/2 far away (`NedAngularFactor`, checked against finite differences of L(F) in the tests). The photon
Hamiltonian becomes H = ½(-E²/f + f p_r² + h (p_θ² + L²/sin²θ)/r²). E, L and the total angular momentum (Carter's
constant) are still conserved, as h multiplies the whole angular part.

**Shadow.** A photon of impact parameter b turns where 1/b² = W(r) = f h / r², so the critical impact parameter is
b_c = 1/√(max W) (`StaticLightRing`). h < 1 weakens the angular barrier, and light needs a larger b to escape:

| q/M | light ring (metric) | b_c (metric) | light ring (NED) | b_c (NED) |
|---|---|---|---|---|
| 0 | 3 | 5.19615 | 3 | 5.19615 |
| 0.8 | 2.49019 | 4.55029 | 2.51385 | 4.60691 |
| 1.0 | 2.05445 | 4.03799 | 2.14345 | 4.21875 |
| 1.2 | none | none | 1.23999 | 3.52990 |

Past the extremal charge the metric has no light ring left, but the effective metric still has one.

**Launch.** In the ZAMO (here: static) frame the dispersion relation is ω² = k_r² + h (k_θ² + k_φ²): light is
anisotropic, and its rays, along the group velocity ∝ (k_r, h k_θ, h k_φ), are not along the wave vector. A pixel
sees along a ray, so the launch takes the pixel direction n as the ray and sets k = c (n_r, n_θ/h, n_φ/h) with
c = 1/√(n_r² + (n_θ² + n_φ²)/h) (`MakePhotonFromZamoDirection`, `launchPhoton`).

**Optical boundary.** h falls to 0 at s = 0.88607541 (`kNedOpticalBoundaryS`), r_Φ = q²/(2M · 0.88607541). Inside it,
the effective light cone degenerates (Φ < 0 while L_F > 0) and geometric optics no longer applies. While there is a
horizon, r_Φ lies inside it (r_Φ ≤ 0.63 M < r₊). For a horizonless object it lies outside the core, and the renderer
**absorbs** rays that reach it (`GeodesicStatus::Absorbed`, ray inspector fate "absorbed at the NED optical
boundary"). That is a modelling choice: what happens to an electromagnetic wave there is outside geometric optics.
So with NED light, even a horizonless Bronnikov object shows a dark core, bounded by its light ring.

**Frequencies.** p_t = -E is still conserved and ω = -k_μ u^μ is still what an observer measures, so the disk
redshift g = 1 / (u^t (E - ΩL)) holds unchanged. The emitting gas moves on timelike geodesics of the metric itself.

## 5. Orbits, disk, tidal forces

Massive particles are neutral and follow the metric: the geodesic bodies, the ISCO and the Page–Thorne disk (whose
√-g = r holds for any f with g_tt g_rr = -1) take the general numerical path of charged holes
(`EvaluateEquatorialMetric` with f = 2 m(r)/r). `PhotonOrbitRadius` is the outermost maximum of f/r², where circular
orbits stop being timelike. The bisection used for Kerr–Newman would fail here, because circular orbits become timelike
again in the core of a horizonless object. Bronnikov's object is static: its static limit (`ErgosphereRadius`) is the
horizon, and there is no frame dragging.

The tidal tensor uses the exact Riemann tensor of a static, spherically symmetric metric in the static orthonormal
frame (`StaticFrameRiemann`):

    R_t̂r̂t̂r̂ = f''/2,  R_t̂θ̂t̂θ̂ = R_t̂φ̂t̂φ̂ = f'/2r,  R_r̂θ̂r̂θ̂ = R_r̂φ̂r̂φ̂ = -f'/2r,  R_θ̂φ̂θ̂φ̂ = (1 - f)/r².

`tests/unit/physics/tidal_tests.cpp` checks it against the Riemann tensor of the coordinate metric.

## 6. Limitations

- Static only; spin is ignored (no exact rotating solution).
- The `Straight` and `AnalyticLens` transports approximate every hole by Schwarzschild lensing. Only `Integrated`
  draws Bronnikov's shadow and NED light.
- The camera's aberration (`boostPhoton`) and the volumetric disk's path length assume an isotropic light cone. Near
  the hole that is off by O(1 - h) = O(3s²/2), about 10⁻³ at r = 20 M for q = M.
- A horizonless object's inner (stable) light ring is not reported by `StaticLightRing`, only the outer one.
- The thin disk's inclination factor μ uses p_θ̂ / E_local, the wave vector, not the ray.

## Sources

- Bronnikov, K. A. (2001). *Regular magnetic black holes and monopoles from nonlinear electrodynamics.* Phys. Rev. D 63, 044005.
- Novello, M., De Lorenci, V. A., Salim, J. M. & Klippert, R. (2000). *Geometrical aspects of light propagation in nonlinear electrodynamics.* Phys. Rev. D 61, 045001.
- Bardeen, J. M., Press, W. H. & Teukolsky, S. A. (1972). Astrophys. J. 178, 347 (circular orbits; the general path is its numerical form).
