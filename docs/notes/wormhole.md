# Wormholes

These notes explain how MoleHole models Interstellar's wormhole: the metric, the scene around a mouth, how light and
the camera cross the throat, the two skies, and what is validated.

Code: `src/physics/wormhole.cppm` (metric, embedding, geodesics, crossing map), `src/simulation/wormholes.cppm`
(mouths in a scene, universes, camera crossing), `shaders/wormhole.glsl` (GPU tracer), `FillWormholeData` in
`src/rendering/render_data.cppm`, `WormholeEmbeddingOverlay` in `src/rendering/orbit_overlays.cppm`, the camera
crossing in `plugins/viewport_layer.cpp` (`CrossWormholeThroats`). Tests: `tests/unit/physics/wormhole_tests.cpp`.
Scene: `templates/wormhole.yaml`.

---

## 1. The metric

The film's wormhole is the "Dneg" wormhole of James, von Tunzelmann, Franklin & Thorne (2015):

    ds² = -dt² + dℓ² + r(ℓ)² (dθ² + sin²θ dφ²)

    r = ρ                                          for |ℓ| ≤ a
    r = ρ + M (x arctan x - ½ ln(1 + x²)),  x = 2(|ℓ| - a)/(π M)   for |ℓ| > a

ℓ is the proper radial distance through the wormhole: positive on one side, negative on the other, with no coordinate
singularity at the throat ℓ = 0. ρ is the throat radius, 2a the length of a cylindrical interior, and M a mass
parameter that sets the lensing width W = 1.42953 M. Far away r ≈ |ℓ|, so each side is asymptotically flat.
Because r' = (2/π) arctan x, r is C¹ at |ℓ| = a, and r'' jumps there from 0 to 4/(π² M).

A mouth's inspector takes the paper's parameters (throat radius ρ, length 2a, lensing width W). The film used
2a = 0.01 ρ and W = 0.05 ρ (`templates/wormhole.yaml`, with ρ = 1 km).

g_tt = -1 everywhere. There is no gravitational redshift between the two sides, a particle at rest stays at rest,
and nothing pulls on it. All the physics is the shape of space.

## 2. Geodesics

By spherical symmetry every geodesic stays in a plane. In that plane, with E = -p_t and B = p_φ conserved:

    H = ½ (-E² + p_ℓ² + B²/r²),  dℓ/dλ = p_ℓ,  dp_ℓ/dλ = B² r'/r³,  dφ/dλ = B/r²,  dt/dλ = E.

H = 0 for light and -½ for a particle. The potential B²/r² peaks at the throat, where r = ρ is smallest, so the throat
is the photon sphere. Light with B < ρ crosses, light with B > ρ turns back, and light with B near ρ winds around the
throat. Both the CPU (`TraceWormholeOrbit`) and the GPU integrate with classical RK4 at an affine step of 0.03 r(ℓ).
The angle swept per step is then at most 0.03 rad.

A static observer at ℓ sees light arriving at angle ψ to the inward radial with B = r(ℓ) sin ψ. **The other side
therefore fills a disc of angular radius asin(ρ/r(ℓ))** around the throat (`OtherSideAngularRadius`), with an infinite
sequence of ever thinner images at its rim. Past the rim, our own universe appears lensed: whatever lies behind the
mouth becomes an Einstein ring around it.

## 3. A mouth in the scene

The scene is flat space. A mouth (`WormholeComponent` on an entity with a Transform) replaces a ball of radius
R = 25 ρ + a + 40 W, its *lensing region*, with the wormhole. The deflection at R is below 0.1°.

- A point at world distance d ∈ [ρ, R] from the centre has ℓ = ℓ_R (d - ρ)/(R - ρ), where ℓ_R is the proper
  distance at which r = R. Beyond R, ℓ and d grow together.
- The map is continuous. A camera that flies in reaches ℓ = 0 at the sphere d = ρ, and that sphere is the throat.
- Inside the lensing region, proper and world distance differ by a few per cent (`EllOfWorldDistance`).

**Pairs.** A mouth's `Exit` names another mouth. Both mouths share ℓ and the angles. In each mouth's local frame, a
direction n on one side is `Mirror n` on the other, where Mirror flips local z. A vector v at n maps to
`Mirror (v − 2 (v·n) n)`: its radial part flips, because inward on one side is outward on the other. That map is a
proper rotation, so whatever crosses keeps its handedness (`CrossThroatVector`, tested). A mouth without an Exit opens
into a separate universe, of which only its sky (`FarSky`) is seen. Both mouths of a pair should have the same shape:
each ray uses the shape of the mouth it enters, and the viewport warns about mismatches.

**Universes and skies.** Every point of the scene belongs to the universe of its nearest mouth, and that mouth's
`Sky` is the sky seen there (empty means the default sky). Rays carry their universe through the throat. This makes the
Saturn side and the Gargantua side of the film one scene with two skies. The tracer has one extra sky texture
(binding 4): the first `Sky`/`FarSky` named in the scene. A different one gets the default sky and a viewport warning.
`debug.sky = Checkerboard` reverses the second universe's colours, which tells the two apart at a glance.

## 4. Rendering

`traceScene` (`shaders/wormhole.glsl`) runs first for every camera and body-probe ray, in the Lensed and Integrated
transports:

1. Find the first lensing region the straight ray reaches (or the one the camera is in), testing spheres and meshes on
   the way.
2. Integrate the null geodesic in the orbital plane spanned by the radial direction and the ray. Objects are tested
   along chords of the path in the world, on whichever side the ray is.
3. The ray leaves either on this side, or out of the paired mouth (mapped as above), or into an unpaired mouth's far
   sky.
4. Continue with the next mouth (at most 4 hops), then with the black-hole tracers from wherever the ray came out.
   g_tt = -1, so no frequency changes along the way, and the black-hole tracer's redshift starts afresh where the ray
   comes out.

Each frame uploads the mouths (`FillWormholeData`, at most 4) relative to the camera, so they keep full float
precision near the camera.

Inside a lensing region, the camera never uses a body's local frame (`ChooseLocalFrame`), because rays must start at
the camera to find the throat.

**Kernel size.** GPU compilers inline every function at every call site. `traceScene` is therefore one loop with exactly
one call of `segmentObjectHit` (which carries the whole sphere, body, atmosphere and terrain shading) and one call of
`traceBlackHoles` (the Kerr marcher and the hybrid tracer), even when the scene has no mouths. The first version had an
early `return traceBlackHoles(...)` for mouthless scenes and two extra object tests. That inlined both black-hole
tracers twice and doubled the tracer kernel: 283k → 601k SPIR-V words, 0.93 → 2.09 MB of RDNA3 code, 13k → 32k spilled
VGPRs. Every pixel got slower, Schwarzschild included, and heavy scenes ran single GPU submissions past the driver's
timeout ("device lost"). Fixed, it is 327k words, 1.09 MB and 16k spills. `RADV_DEBUG=shaderstats,nocache` prints these
numbers. Keep checking them when adding a call to a large function in the tracer.

## 5. Flying through

The free-fly camera's move each frame is checked against every throat sphere (`CrossWormholes`). A move that reaches
one continues out of the paired mouth, d below the throat becoming d above the other one, with the camera turned by
the crossing map. An unpaired mouth stops the camera at its throat, since there is nowhere to go. ℓ is continuous
across the throat, and so is the image, because the tracer uses the same map.

## 6. Debug aid: the embedding diagram

`overlay.wormhole_embedding` draws each mouth's embedding diagram (the paper's Fig. 3). It is the wormhole's equatorial
plane as a surface of revolution in flat space, with radius r(ℓ) and height z(ℓ) = ∫₀^ℓ √(1 - r'²) dℓ
(`EmbeddingHeight`), out to r = 4ρ, about the mouth's local z axis. This side is cyan, the other side magenta, and the
throat white.

## 7. Validation

`tests/unit/physics/wormhole_tests.cpp`:

- r(ℓ) against its closed form and finite-difference derivatives. The embedding satisfies dz² + dr² = dℓ².
- The Hamiltonian is conserved for light and particles. A particle at rest stays at rest, and radial motion crosses at
  constant speed.
- The swept angle φ agrees with Simpson quadrature of dφ/dℓ = (B/r²)/√(1 - B²/r²), both for crossing rays and for
  rays that turn back (with the substitution ℓ = ℓ_t + u² at the turning point). The error is below 10⁻⁶ rad at a
  quarter of the GPU's step, and below 2·10⁻⁴ rad at the GPU's step.
- **The view of the other side** (the paper's figures at several throat radii): for ρ = 0.5, 1 and 3 and camera
  distances of 1.5, 4 and 12 ρ, rays inside the angle asin(ρ/r) cross and rays outside it do not, to 0.1 % of the
  angle. Rays ever closer to the rim wind ever more often.
- Crossing maps are proper rotations and invertible. The camera comes out of the paired mouth at the mirrored depth,
  moving away from it, and stops at an unpaired one. The GPU upload layout is also checked.

## 8. Limitations

- Rays reach a mouth along straight lines. A black hole between the camera and a mouth does not bend them on the way
  in (it does on the way out). In the film the two are far apart.
- The `Straight` transport (Flat profile) ignores wormholes.
- At most 4 mouths and one sky besides the default.
- Only the free-fly camera crosses throats. Scene entities (ships, scripted cameras, rigid bodies) and geodesic bodies
  do not cross yet, though the CPU geodesics for particles exist (`LaunchWormholeOrbit`, `TraceWormholeOrbit`).
- The ray inspector does not follow rays into a mouth.
- The tidal tensor of the wormhole exists (`WormholeTidalTensor`, `tidal_forces.md` §5) but is not shown in the
  camera readout, the overlay or the Tidal Stretch node.
- The validation checks the size of the other side's image and the deflection against quadrature. It is not a
  pixel-by-pixel comparison with the paper's figures, whose camera positions and environment maps are not available.

## Sources

- James, O., von Tunzelmann, E., Franklin, P. & Thorne, K. S. (2015). *Visualizing Interstellar's Wormhole.* Am. J. Phys. 83, 486.
- Morris, M. S. & Thorne, K. S. (1988). *Wormholes in spacetime and their use for interstellar travel.* Am. J. Phys. 56, 395.
- Ellis, H. G. (1973). *Ether flow through a drainhole.* J. Math. Phys. 14, 104.
