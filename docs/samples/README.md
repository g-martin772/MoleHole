# Samples

Pictures and videos of the Bronnikov black hole, the wormhole (M4) and the tidal forces (M3), rendered by
`tools/gen_samples.sh` from the scenes in `templates/`. Each file has a `.render.yaml` sidecar with the exact settings,
GPU and commit, so it can be reproduced. Regenerate all of them with `tools/gen_samples.sh`, or one with
`tools/gen_samples.sh <name>`. The textured samples need the planet maps (`python3 tools/fetch_textures.py`).

| File | Scene | What it shows |
|---|---|---|
| `bronnikov.png` | `templates/bronnikov.yaml` | Bronnikov's regular magnetic black hole (q* = 0.8) with light on the effective metric of nonlinear electrodynamics. Horizon 1.61 M, shadow b_c = 4.61 M. `docs/notes/bronnikov.md` |
| `bronnikov-compare.png` | same, `compare.overrides=spacetime.ned_photons=false` | Left: NED light. Right: null geodesics of the metric, with a slightly smaller shadow (4.55 M). |
| `wormhole.png` | `templates/wormhole.yaml`, Traced | Interstellar's wormhole (ρ = 1 km, 2a = 0.01 ρ, W = 0.05 ρ). Through the throat the far universe, its sky and a blue planet; the red planet behind the mouth becomes an Einstein ring around it. `docs/notes/wormhole.md` |
| `wormhole-universes.png` | same, `debug.sky=Checkerboard`, `overlay.wormhole_embedding=true` | The two universes told apart: ours red and yellow, the far one with reversed colours inside the throat. Over it, the embedding diagram: this side cyan, the other magenta, the throat white. |
| `wormhole-approach.mp4` | `templates/wormhole-approach.yaml` | The camera flies from 40 km to 1.3 km from the mouth. The far universe grows until it fills the view. |
| `ocean-tide.png` | `templates/ocean-tide.yaml` | The equilibrium tide of a shallow (5 km) ocean world 2 × 10¹¹ m from a 10⁶ M☉ hole: the water gathers in two caps under the 33 km bulges, towards and away from the hole, and leaves the floor dry between them. `docs/notes/tidal_forces.md` §8 |
| `ocean-tide-rocking.mp4` | same | The planet is tidally locked and rocks 25° every 6 s (a demonstration amplitude). The caps stay with the field while the cratered floor rocks beneath them, the mechanism of Miller's waves (which need only 0.22°). |
| `roche-fall.mp4` | `templates/roche-fall.yaml` | A rocky moon falling towards a 10⁶ M☉ hole crosses its Roche limit (5.57 × 10¹⁰ m) and breaks into 8 fragments, seen from a camera falling alongside. `docs/notes/tidal_forces.md` §7 |

Not rendered here:
- `templates/roche.yaml`, the same moon falling from farther out. Its break-up is checked headlessly with
  `--simulate`.
- Miller's planet with its tide in `templates/interstellar-bodies.yaml`. Its ±1 km waves on a 6371 km planet are a
  planetary swell, not visible in a picture.
