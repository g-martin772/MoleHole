# Tidal forces: the tidal tensor and what is built on it

These notes cover milestone M3 in `docs/RELEASE_1_GOAL.md`. They describe the code; the physics and its sources are in
two reference notes:

- `tidal_tensor_references.md`: definition, Schwarzschild, Kerr (type D, Carter frame, Ψ₂), Kerr–Newman, boosts,
  Marck's circular-orbit eigenvalues, SI conversion
- `tidal_effects_references.md`: gravity-gradient torque, spaghettification, Roche limit and tidal disruption, debris,
  ocean tides, tidal locking

Stages:

| Stage | Content | State |
|---|---|---|
| 1 | Tidal tensor for any observer (CPU, double) | done |
| 2 | Readout (camera window, HUD), tensor glyph overlay, Tidal Stretch node | done |
| 3a | Gravity-gradient torque on rigid bodies | done (§6) |
| 3b | Spaghettification: jointed composites in the body's local frame (needs joints in gpp) | planned |
| 4 | Roche check and break-up into fragment geodesic bodies | done (§7) |
| 5 | Equilibrium ocean tide on terrain with an ocean | done (§8) |

Conventions follow `observers.md`: G = c = 1, Boyer–Lindquist coordinates, units of the hole's mass M.

---

## 1. Stage 1: the tidal tensor

Code: `src/physics/tidal.cppm` (`:Physics.Tidal`). Tests: `tests/unit/physics/tidal_tests.cpp`.

The tidal tensor of an observer with 4-velocity u and spatial axes e_i is

    E_ij = R_αβγδ e_i^α u^β e_j^γ u^δ,      d²ξ^i/dτ² = −E^i_j ξ^j

so a negative eigenvalue stretches and a positive one squeezes. A static observer in Schwarzschild sees
diag(−2M/r³, M/r³, M/r³) along (r̂, θ̂, φ̂).

**Why no derivatives of the metric.** The obvious route, Christoffel symbols and their derivatives from
`MetricTensor`, is used only in the test. In the throat of a near-extremal hole g_rr ≈ (M/(r − M))² is about 10⁹ at
Miller's orbit, and finite differences lose every digit. Instead the curvature is written down exactly in Carter's
orthonormal frame and Lorentz transformed:

1. **Carter's frame** (`CarterFrameVelocity`). Its observer circles the axis with Ω = a/(r² + a²) and shares e_r̂ and
   e_θ̂ with the ZAMO. Relative to the ZAMO it moves along φ̂ with

       v_C = a sinθ √Δ / (r² + a²)

   from v = (Ω − ω) ϖ/α and A − (r² + a²)(2Mr − Q²) = ΔΣ. Δ is the factored `HorizonDelta`, so v_C keeps its precision
   at the horizon, where it goes to 0.
2. **The Riemann tensor in that frame** (`CarterFrameRiemann`):
   - Weyl part from Ψ₂ = −M/ρ̄³ + Q²/(ρ ρ̄³) with ρ̄ = r − i a cosθ. The electric and magnetic parts are diagonal,
     E − iB = Ψ₂ diag(2, −1, −1). C_0i0j = E_ij, C_0ijk = ε_jkl B_li, C_ijkl = −ε_ijp ε_klq E_pq.
   - Ricci part of the Maxwell field (R = 0): R_ab = (Q²/Σ²) diag(1, −1, 1, 1), added as
     ½ (η_ac R_bd − η_ad R_bc − η_bc R_ad + η_bd R_ac).
3. **The observer** (`TidalTensor`). Its frame relative to the ZAMO is `BoostMatrix(v)`, the matrix form of
   `ObserverTetrad`; the ZAMO relative to Carter's frame is `BoostMatrix(−v_C)`. Their product gives the observer's
   frame in Carter components, and `ContractTidal` contracts it with the Riemann tensor. The result is along the
   observer's own axes, the boosted ZAMO axes of `ObserverTetrad`.

**The sign of B.** The literature is inconsistent on it (`tidal_tensor_references.md` §3: Zhang et al. 2012 give both
signs in different equations). E alone does not care, but a boosted observer's E mixes in B, so the sign matters for
every moving observer in Kerr. It was fixed against the coordinate Riemann tensor: with E + iB the off-diagonal
E_r̂θ̂ of boosted observers came out with the wrong sign; with E − iB all cases agree.

**Other functions.**
- `TidalTensor(p, state)` uses the momentary velocity of a geodesic (`ZamoVelocity`), for geodesic bodies.
- `TidalTensorSi` multiplies by c²/r_g² = c⁶/(GM)², giving s⁻². Times a length it is the tidal acceleration across it.
- `PrincipalAxes` diagonalises the symmetric tensor (cyclic Jacobi), eigenvalues ascending: [0] is the strongest
  stretch, [2] the strongest squeeze.

## 2. Validation

| Test | Checks |
|---|---|
| Schwarzschild static | diag(−2M/r³, M/r³, M/r³), 10⁻¹⁴ |
| Radial boosts | a radially moving observer, including a raindrop near the horizon, sees the static tensor (`tidal_tensor_references.md` §2, derived) |
| Reissner–Nordström | radial −2M/r³ + 3Q²/r⁴, transverse M/r³ − Q²/r⁴ |
| Coordinate Riemann | the closed form against R_abcd from central differences of `MetricTensor` (h = 10⁻³), contracted with `ObserverTetrad`: Schwarzschild, Kerr a = 0.9 and 0.998, Kerr–Newman, on and off the equator, boosts in all directions; agreement to 10⁻⁵ M/r³ |
| Vacuum trace | tr E = 0 for any observer in Kerr |
| Circular orbits | eigenvalues −(M/r³)(2 + 3K/r²), M/r³, (M/r³)(1 + 3K/r²) with K = (L − aE)² (Marck 1983, as quoted by Wiggins & Lai 2000), squeeze axis along θ̂: Schwarzschild, Kerr a = 0.9, and Miller's orbit |
| Principal axes | M x = λ x, unit vectors |
| SI | radial 2GM/r³ for a 10 M☉ hole at 1000 km |

The coordinate-Riemann test is the independent check: it shares no code with the closed form except `MetricTensor`
and `ObserverTetrad`, both tested in `observer_tests.cpp`.

## 3. Result: Miller's planet is above the Roche limit

On Miller's orbit (a = 1 − 1.3 × 10⁻¹⁴, r − M = 4 × 10⁻⁵ M, `interstellar_planets.md`) the orbiting observer's
eigenvalues are

    (−3.00, 1.00, 2.00) / M²        K = (L − aE)² = 1/3

finite, as Ψ₂ ≈ −1/M² there, and in agreement with Marck's closed form (the test checks it to 10⁻⁶). For
Gargantua at 10⁸ M☉ (GM/c³ = 492.6 s) and the planet of `interstellar_planets.md` (R = 6371 km, g = 12.75 m/s²,
ρ = 7160 kg/m³), derived:

    E_max = 3 / (GM/c³)² = 1.24 × 10⁻⁵ s⁻²
    tidal acceleration across R:  79 m/s² = 6.2 g_planet
    E_max / (G ρ) = 26       (rigid Roche limit 4.19, fluid 0.57; tidal_effects_references.md §3)

So with these parameters the planet is torn apart, not "deformed but not disrupted" (Schnittman 2019, quoting Thorne).
Because E ∝ 1/M², the rigid criterion needs Gargantua ≳ 2.5 × 10⁸ M☉ and the fluid one ≳ 7 × 10⁸ M☉ at this density.
The film quotes Gargantua as "at least" 10⁸ M☉ (Thorne 2014; `geodesic_bodies.md` §7), so a heavier hole keeps the
time dilation (it depends only on r/M and a) and saves the planet.

**Decision: `templates/interstellar-bodies.yaml` uses 10⁹ M☉.** All positions were scaled by 10 (cameras keep their
offsets from their planets), so r/M is unchanged; orbital speeds in m/s do not depend on M, so `TimeScale` stays. At
10⁹ M☉: E_max = 1.24 × 10⁻⁷ s⁻², E R = 0.06 g_planet, E_max / (G ρ) = 0.26, below the fluid limit 0.57.
`gargantua-orbits.yaml` (M1, no planet) keeps 10⁸ M☉.

The equilibrium-tide formula h = ½ E R²/g gives 2 × 10⁷ m at 10⁸ M☉, three planet radii: outside its range
(`tidal_effects_references.md` §5). At 10⁹ M☉ it is 2 × 10⁵ m (3 % of R): inside the range of the linear formula,
but a static bulge 200 km high, not the film's 1.2 km waves. Stage 5 still needs a design target for the waves.

## 4. Stage 2: readout, overlay and node

Code:
- `src/simulation/tidal_readout.cppm` (`:Simulation.TidalReadout`): `TidalSample` (eigenvalues in s⁻², axes as world
  directions), `MakeTidalSample`, `BodyTidalSample`, `TidalStretchAcrossMs2`
- `BoyerLindquistBasisWorld` in `src/simulation/geodesic_module.cppm`, now shared with `AberrateForCamera`
- `ObserverReadout::Tidal` in `src/simulation/observer_readout.cppm`
- `AppendTidalGlyph`, `TidalAxesOverlay` in `src/rendering/orbit_overlays.cppm`, drawn by `OverlayGeometryStage`
- render settings `overlay.tidal_axes`, `overlay.tidal_axes_scale`; legend `kTidalAxesLegend`
- the camera window's Observer section (`plugins/camera_window_layer.cpp`), the HUD gizmo and body labels
  (`plugins/viewport_hud_layer.cpp`)
- node `NodeSubType::TidalStretch` with `ObserverTidalStretchAt` in `src/simulation/orbit_tools.cppm`

Tests: `tests/unit/simulation/tidal_readout_tests.cpp`, the Tidal Stretch cases in `relativity_nodes_tests.cpp` and
`script_runtime_tests.cpp` (interpreter against Luau).

**Which observer, which metric.** The readout follows the rules of the rest of the Observer section
(`observers.md` §7): a camera riding a Geodesic Body in free fall gets the body's tensor in its hole's full metric;
otherwise the `camera.observer` preset at the camera position, in the render metric, with the ZAMO after a fallback.
Glyphs are drawn for every Geodesic Body in free fall, except the one a riding camera sits on (its tensor is the HUD
gizmo). The Tidal Stretch node uses the first hole's full metric, as Clock Rate does.

**Axes in the world.** The eigenvectors are components along the observer's boosted ZAMO axes. They are drawn along
the world directions the renderer gives the ZAMO's (r̂, θ̂, φ̂) (`BoyerLindquistBasisWorld`, as `blBasis` in
`kerr.glsl`). For a static observer in Schwarzschild the stretch axis points exactly at the hole (tested).

**The glyph.** Three axes through the body, each with a half-length of `overlay.tidal_axes_scale` body radii times
|λ|/|λ|_max: red with outward arrowheads for stretch, blue with inward ones for squeeze. On a circular orbit there is
one stretching axis, nearly radial, and the strongest squeeze is perpendicular to the orbital plane (tested). A body
without a Sphere uses 1 % of M of its hole as its radius.

**Readout values.**
- Tidal stretch: −λ_min in s⁻², and the acceleration difference across 2 m in Earth gravities (a person falling feet
  first).
- Tidal squeeze: λ_max in s⁻².
- HUD body label: the stretch, and across the Sphere's radius in Earth gravities.

**Rendered check.** `templates/m1-orbits.yaml` exported with `overlay.tidal_axes=true`: every body's red axis points
at the hole, and the blue axes are perpendicular to it.

## 5. Other metrics

**Bronnikov** (`docs/notes/bronnikov.md`). `CarterFrameRiemann` hands a Bronnikov hole to `StaticFrameRiemann`, the
exact Riemann tensor of a static spherical metric in terms of f, f' and f''. It is checked against the coordinate
Riemann tensor (two cases in the table of §2).

**Wormhole** (`docs/notes/wormhole.md`). `WormholeFrameRiemann` gives the Dneg metric
ds² = −dt² + dℓ² + r(ℓ)² dΩ² in the static frame: R_ℓ̂θ̂ℓ̂θ̂ = R_ℓ̂φ̂ℓ̂φ̂ = −r''/r, R_θ̂φ̂θ̂φ̂ = (1 − r'²)/r², and every
component with t̂ is zero. `WormholeTidalTensor` boosts it to any observer (`BoostMatrix`, `ContractTidal`), and
`WormholeTidalTensorSi` converts it to s⁻². g_tt = −1, so an observer at rest feels nothing. Radial motion gives the
transverse stretch −γ²v² r''/r of Morris & Thorne (1988, eq. 49). Tests check the static, radial and tangential cases
and compare the curvature with Morris & Thorne's b(r) form (b = r(1 − r'²), b' from finite differences).

r'' peaks just past the cylinder at 4/(π² M). For the film's wormhole (ρ = 1 km, W = 50 m, so M = 35.0 m), a
traveller 2 m tall crossing at 1 km/s feels 2.36 g⊕ across their body. To stay under 1 g⊕ the Endurance has to cross
slower than about 650 m/s. The film does not say how fast it went, so this is a constraint for the M6 mission script.
Nothing in the UI shows the wormhole tensor yet: the readout, overlay and node all refer to black holes.

## 6. Stage 3a: gravity-gradient torque on rigid bodies

Code:
- `src/simulation/tidal_torque.cppm` (`:Simulation.TidalTorque`): `NewtonianTidalTensor`, `HoleTidalTensorWorld`,
  `RigidBodyTidalTensor`, `GravityGradientAngularAcceleration`
- `GravitySimulationModule::ApplyTidalTorque` in `src/simulation/gravity_module.cpp`
- the `TidalResponse` component (`TidalResponseComponent` in `components.cppm`)

Tests: `tests/unit/simulation/tidal_torque_tests.cpp`.

**The torque.** τ_i = −ε_ijk E_jl I_lk (`tidal_effects_references.md` §1). In the body's principal frame, with moments
I_x, I_y, I_z, it is Euler's form τ_x = E_yz (I_y − I_z), τ_y = E_zx (I_z − I_x), τ_z = E_xy (I_x − I_y). E is
rotated into that frame, and the torque is divided by the moments and rotated back. PhysX gets an angular
acceleration (`PxForceMode::eACCELERATION`), not a torque. Only the ratios I/m enter that way, and the moments
themselves of planet-sized bodies overflow PhysX's floats (an Earth mass at 10⁹ m has I ≈ 10⁴² kg m²). The principal
moments and axes are PhysX's own (`getMassSpaceInertiaTensor`, `getCMassLocalPose`), so every collider shape is
covered. Spheres feel no torque.

**The field.** Every black hole contributes its relativistic tidal tensor (`MakeTidalSample`) for an observer moving
with the body's PhysX velocity, taken as its velocity relative to the local ZAMO. Inside a horizon it contributes
nothing. Every other dynamic mass contributes the Newtonian GM/d³ (δ − 3 d̂d̂ᵀ). The gravity multiplier and the body's
`GravityScale` scale the torque as they scale the force. Geodesic bodies, kinematic and static bodies, and bodies
without gravity get none.

**Tidal Response.** Without the component a body feels the physical torque. `Torque = false` switches it off.
`Scale` multiplies it: above 1 is for demonstrations and not physical.

**Validation.**
- Euler's form agrees with the Newtonian vector form τ = (3GM/r³) r̂ × (I r̂) for rotated bodies and off-axis
  directions, to 10⁻¹².
- The Newtonian tensor is (−2, 1, 1) GM/r³ and traceless. Far from a hole the relativistic one agrees with it to
  10⁻³.
- Through PhysX: an 8 × 2 × 2 m box 10⁴ km from a solar-mass hole, tilted 30° from the radial direction, spins back
  towards alignment at the predicted 3GM/r³ (I_long − I_short) cos 30° sin 30° / I_short, within 3 % after 0.5 s.
  It doesn't spin when switched off, when it is a sphere, or without gravity.

**Limitations.**
- First order in the body's size (quadrupole). The Mathisson–Papapetrou spin–curvature force and the precession of
  the body's axes by frame dragging are not included.
- The relativistic field uses the body's world velocity as its velocity relative to the ZAMO, ignoring frame dragging
  and the Boyer–Lindquist (not Fermi) placement of the axes. Both are small where rigid bodies fly.
- PhysX still integrates the translation with the Newtonian force of the gravity module.
- There is no torque from a wormhole. Its tidal tensor exists (§5), but the gravity module has no wormhole term, and a
  body at rest there feels nothing anyway.

## 7. Stage 4: the Roche check and break-up

Code:
- `src/simulation/tidal_breakup.cppm` (`:Simulation.TidalBreakup`): `CriticalTidalStretch`, `BodyRadius`,
  `BodyDensity`, `FragmentOffsets`, `FragmentGuid`, and `TidalBreakupModule` (phase PostSim, registered in
  `MakeAppSimulationModules` and the headless modules of `--simulate` and `--replay`)
- the Roche fields of `TidalResponseComponent`
- the "Roche stress" line of the HUD body labels

Tests: `tests/unit/simulation/tidal_breakup_tests.cpp`. Scene: `templates/roche.yaml`.

**The check.** Every body with a `TidalResponse` that can be checked gets a stress λ/λ_crit each tick:
- λ is its strongest tidal stretch: the geodesic body's tensor (`BodyTidalSample`), or for a dynamic rigid body the
  field of §6 (`RigidBodyTidalTensor`, scaled like the gravity force).
- λ_crit = k G ρ (`tidal_effects_references.md` §3): k = 4π/3 for a rigid body, where the tidal pull at the surface
  equals the surface gravity; k = 2 × 0.0901 π = 0.566 for a fluid one (the synchronous Roche ellipsoid); or a custom
  k. Against a Newtonian λ = 2GM/d³ these give the classical d = 1.26 and 2.455 R_M (ρ_M/ρ)^⅓ (tested).
- ρ is the component's `Density`, or the RigidBody's mass over the volume of the body's Sphere (or of its collider).
  A body without a density, and a geodesic body that is not in free fall, show no stress.

**The break-up.** With `Breakup` on and stress ≥ 1, the body is replaced at the end of the tick by k³ fragments
(`FragmentsPerAxis` k = 2 to 4). They are spheres of radius R/k in a cube aligned with the stretch axis, so they touch
without reaching past the body, and each carries a k³-th of the mass. They keep the body's look (its Sphere), its
`TidalResponse` (with Breakup off: debris never breaks again, or it would cascade without end), and its velocity at
their own place:
- a rigid body's fragments get v + ω × r through a `VelocityComponent`;
- a geodesic body's fragments are geodesic bodies of the same hole launched with its velocity relative to the local
  ZAMO.

This is the frozen-in approximation (§4 there). The energy spread of the debris is not put in by hand; it comes from
the depths at which the fragments sit, ΔE ≈ (GM/r²) R across the body. Fragment guids are hashed from the body's, so
a replay breaks up identically.

**Validation.**
- The constants reproduce the classical rigid and fluid Roche distances.
- A rigid body 10% outside its Roche distance from a solar-mass hole reads stress (1/1.1)³ and stays whole. 10% inside,
  it breaks into 8 fragments that conserve its mass, are centred where it was and move with its velocity. They stay
  debris on later ticks, though each is still past the limit.
- A geodesic body on a circular orbit inside the limit breaks up, and its fragments' specific energies span
  (M/r²) R (in c², lengths in M) to 2%.
- In `templates/roche.yaml` the falling moon breaks at stress 1.00 at 5.5 × 10¹⁰ m. The predicted rigid Roche distance
  is 5.57 × 10¹⁰ m (headless `--simulate`).

**Limitations.**
- One break-up into a fixed number of equal fragments, not a continuous fluid disruption. Partial disruption (stripping
  only the outer layers) is not modelled.
- The criterion is the quasi-static one, first order in the body's size. Its own rotation and its self-gravity profile
  only enter through the choice of k.
- The fragments' spin is not kept for geodesic bodies (they have no spin). A rigid body's fragments inherit its
  angular velocity.
- N-body bodies (`NBodyComponent`) are not checked.

## 8. Stage 5: the ocean tide

Code:
- `src/simulation/ocean_tide.cppm` (`:Simulation.OceanTide`): `BodyTidalTensorWorld`, `EquilibriumTide`, `SeaLevel`,
  `OceanLevelOffset`, `LockedRotationAngle`, `EvaluateOceanTide` and `OceanTideModule` (PostSim, after the geodesics
  and the rotation)
- `OceanTideComponent` in `components.cppm`
- `FillTideGpu` in `src/rendering/bodies.cppm`
- `seaLevel`, `seaSlope` and the sea in `terrainHeight`, `terrainIsWater` and `terrainNormal` in `shaders/terrain.glsl`

Tests: `tests/unit/simulation/ocean_tide_tests.cpp`. Scene: `templates/ocean-tide.yaml`, and Miller's planet in
`templates/interstellar-bodies.yaml`.

**The tide.** The sea surface is an equipotential of the body's own gravity g and the tidal potential ½ E_ij xⁱ xʲ, so
it lies

    h(n) = −(1 + k₂ − h₂) R² (n·E·n) / (2g) = n·T·n

above the radius (`tidal_effects_references.md` §5). It is a quadratic form: highest along the stretch axis, lowest
along the strongest squeeze, and traceless, so the mean level stays put. E is the tensor the body feels:
- a geodesic body's own (relativistic, `BodyTidalSample`);
- otherwise the field of §6, from every black hole (relativistic) and every other mass, rigid or N-body (Newtonian).

**The body tides too.** The solid surface (an ocean world's floor, a Terrain's land) moves by h₂ h_eq, with h₂ the
Love number `LoveH`. The sea stands at (1 + k₂) h_eq (`LoveK`: the bulging body's own gravity pulls the water further).
Relative to the floor the ocean tide is therefore (1 + k₂ − h₂) h_eq. Values: rigid 0 and 0 (the default; only the
water moves), the Earth about 0.6 and 0.3, a homogeneous fluid 5/2 and 3/2. A fluid body changes its whole shape and its
ocean column not at all. The renderer adds the body's shift to the land, so the planet's silhouette bulges with it.
`MaxHeight` scales T down to a largest
|h|, keeping its shape. That is the clamp the references recommend where the tide outgrows the linear formula.

**Ocean worlds keep their water.** A body with an `OceanTide` but no Terrain is an ocean world, with a flat floor
`Depth` below the radius. A constant added to h keeps the surface an equipotential. `OceanLevelOffset` picks the
constant c that makes the mean water column max(0, h + c + D) equal to D again (Fibonacci-sampled sphere, bisection).
A deep ocean gets c = 0. A shallow one gathers under the two bulges and leaves the floor dry in between, tinted
`FloorColor`. The equilibrium formula alone would create water there. On the GPU, c goes into T's diagonal:
n·(T + cI)·n = n·T·n + c on the unit sphere. With a Terrain the land holds the ocean, and there is no offset.

**Tidal lock and rocking.** `TidalLock` turns the body's Surface so that longitude 0 faces its geodesic body's hole,
else the nearest black hole, else the stretch axis (`LockedRotationAngle`). It adds a rocking of
`LibrationAmplitude` sin(2π t / `LibrationPeriod`) about the spin axis, with t the body's own time. The bulge follows
the field, not the planet, so the rocking sweeps it back and forth across the surface. That is Thorne's explanation of
Miller's waves (`tidal_effects_references.md` §5; the mechanism is attributed to him but not verified there).

**Rendering.** The renderer evaluates the tide afresh from the scene snapshot every frame (`EvaluateOceanTide`),
because still exports run no simulation. It turns T into the body frame (Rᵀ T R) and uploads it as `TideA`, `TideB`,
`TideC`. The terrain march takes the sea as max(land, n·T·n). Water gets the slope of the tide as its normal, and the
bounding shells include the tide's range. A body with a tide but no Terrain is marched like a Terrain whose land is
flat at −Depth. The relief is traced as geometry only in the camera's local frame (within 20 radii); from farther away
it only changes the shading.

**Miller's planet (the design target).** On its orbit around a 10⁹ M☉ near-extremal Gargantua (§3), with R = 6371 km
and g = 12.75 m/s²:
- the tide is +197 km under Gargantua and opposite, −65.6 km along the orbit and −131 km out of its plane (tested to
  10⁻³; the (−3, 1, 2)/M² eigenvalues hold to a few 10⁻⁴ at r − M = 4 × 10⁻⁵ M);
- rocking by δ about the spin axis changes the sea at a point 45° from the bulge by (H_radial − H_orbit) δ;
- for the film's ±1 km waves, δ = 1 km / 262.4 km = 0.218°. That is the only free parameter, and the planet's
  `LibrationAmplitude` in `templates/interstellar-bodies.yaml` (period 1 h of its own time, "every hour or so").

The planet's ocean is 200 km deep there, so it covers the planet as in the film. A knee-deep ocean like the film's
cannot be in equilibrium with a 330 km tidal range: it would gather in two caps under the bulges, as
`templates/ocean-tide.yaml` shows on a smaller world.

**Validation.**
- The Moon's equilibrium tide on the Earth: +0.357 m under it and opposite, −0.179 m in between, as in the references'
  table. The Love factor scales it, and the clamp keeps its shape.
- A 5 cm ocean world under that tide keeps its water to 10⁻⁶ and is dry between the bulges.
- A locked body's longitude 0 faces its target for tilted spin axes and prime meridians.
- Miller's planet: the tide above, and rocking by 0.2183° moves the sea by ±1.000 km at 45° (10⁻³).
- The tide module's spin frame equals the renderer's `BodyOrientation`.

**Limitations.**
- Equilibrium only. There is no dynamics, resonance, travelling bore or coastline effect. The "waves" are the
  equilibrium bulge sweeping by, a planetary-scale swell, not a breaking wall of water.
- The level offset that conserves water is only computed for ocean worlds, not under a Terrain's oceans.
- From beyond 20 radii the bulge changes only the shading, not the silhouette.
- The rocking amplitude is a design choice, calibrated to the film's wave height, not derived from the planet's
  rotation dynamics.

## Review (2026-11-30)

Stages 1 and 2 were reviewed against the physics and the code:

- the Maxwell Ricci term
- the composition of the boosts
- the Jacobi solver
- the SI conversion
- the readout's choice of observer and metric
- the glyph and HUD orientation
- the node

No defects were found. The gap was the missing tensor for the wormhole metric, added in §5. Stages 3–5 (gravity-gradient
torque, spaghettification, the Roche check and break-up, ocean tides) remain unimplemented, as the table at the top says.

## Limitations (stage 1)

- **First-order tides only.** E is the leading term of the tidal field across a body. Ishii, Shibata & Mino (2005)
  give the third- and fourth-order terms in Fermi normal coordinates; they matter when the body is not small
  against the curvature radius, which is the case on Miller's orbit (R/M = 4.3 × 10⁻⁵ against a curvature radius of
  about M/√3, so they are tiny there).
- **Outside the horizon.** The formulas hold everywhere, but the observer velocities come from the ZAMO, which exists
  only for r > r₊.
- **Charge.** Kerr–Newman is covered by the closed form and the coordinate-Riemann test; there is no independent
  closed form for its circular orbits (Marck's method needs a Ricci-flat spacetime, `tidal_tensor_references.md` §6).

## Limitations (stage 2)

- **Not lensed.** Glyphs are rasterised at the body's coordinate position, like the characteristic radii. Near the
  hole the traced sphere appears displaced by lensing, so the glyph can sit beside its body.
- **Flat placement of the axes.** r̂ and θ̂ of the oblate embedding are orthogonal only to O(a²/r²); the glyph shows the
  directions, not an exact frame.
- **No HUD gizmo in exports.** The camera gizmo is part of the UI; headless exports show the body glyphs only.
- **One scalar node.** Tidal Stretch returns the magnitude only; the axes are not exposed to graphs or Luau yet.

---

*The test statements were checked by running `molehole_tests "[tidal]"`. The numbers in §3 were computed with
40-digit decimal arithmetic from the Kerr circular-orbit formulas and match the test's double-precision values.*
