// Traversable wormholes: the Dneg wormhole of Interstellar (James et al., Am. J. Phys. 83, 486 (2015)). GPU twin of
// src/physics/wormhole.cppm and src/simulation/wormholes.cppm; background in docs/notes/wormhole.md.
//
// A mouth is a ball of radius R (the lensing region) in the scene's flat space. Inside it a ray follows a null geodesic
// of ds² = -dt² + dℓ² + r(ℓ)² dΩ² in its orbital plane; it leaves either on this side (ℓ > 0) or through the throat
// (ℓ < 0): from the paired mouth, or into the far universe of an unpaired mouth, of which only the sky is seen.
// g_tt = -1: frequencies do not change on the way, so the ray simply continues from where it comes out, through the
// black-hole tracers. Every point of the scene belongs to the universe of its nearest mouth, which picks the sky.

const int WORMHOLE_VEC4S = 6;               // kWormholeVec4s in src/rendering/render_data.cppm
const int WORMHOLE_MAX_HOPS = 4;
const float WORMHOLE_STEP_FRACTION = 0.1;   // kWormholeStepFraction
const float WORMHOLE_STEP_ANGLE = 0.03;     // kWormholeStepAngle
const int WORMHOLE_MAX_STEPS = 4000;        // kWormholeMaxSteps

const int WH_THIS_SIDE = 0;
const int WH_PAIR = 1;
const int WH_FAR_SKY = 2;
const int WH_LOST = 3;
const int WH_OBJECT = 4;

struct WormholeMouth {
    vec3 center;
    mat3 frame;   // columns: local axes in the world
    float rho;    // throat radius
    float a;      // half the interior length
    float M;      // mass parameter (lensing width / 1.42953)
    float R;      // radius of the lensing region
    float ellR;   // proper distance at R
    int pair;     // index of the paired mouth, -1 unpaired
    int sky;      // sky of this side (0 default, 1 second)
    int farSky;   // sky beyond an unpaired mouth
    bool objectsNear; // a sphere or mesh may reach into this region or the pair's: test objects along the path
};

int wormholeCount() {
    return int(u_wormholeHeader.x + 0.5);
}

WormholeMouth wormholeMouth(int i) {
    int base = i * WORMHOLE_VEC4S;
    vec4 v0 = u_wormholes[base];
    vec4 v1 = u_wormholes[base + 1];
    vec4 v2 = u_wormholes[base + 2];
    vec4 v3 = u_wormholes[base + 3];
    vec4 v4 = u_wormholes[base + 4];
    WormholeMouth m;
    m.center = v0.xyz;
    m.rho = v0.w;
    m.frame = mat3(v1.xyz, v2.xyz, v3.xyz);
    m.a = v1.w;
    m.M = v2.w;
    m.R = v3.w;
    m.ellR = v4.x;
    m.pair = int(round(v4.y));
    m.sky = int(round(v4.z));
    m.farSky = int(round(v4.w));
    m.objectsNear = u_wormholes[base + 5].x > 0.5;
    return m;
}

// r(ℓ) and dr/dℓ (WormholeRadius)
void wormholeShape(WormholeMouth m, float ell, out float r, out float dr) {
    float outside = abs(ell) - m.a;
    float s = ell < 0.0 ? -1.0 : 1.0;
    if (outside <= 0.0) {
        r = m.rho;
        dr = 0.0;
        return;
    }
    if (m.M <= 0.0) {
        r = m.rho + outside;
        dr = s;
        return;
    }
    float x = 2.0 * outside / (3.14159265 * m.M);
    r = m.rho + m.M * (x * atan(x) - 0.5 * log(1.0 + x * x));
    dr = s * 0.63661977 * atan(x);
}

// World distance from the mouth's centre of a point at ℓ, and back (WorldDistanceOfEll, EllOfWorldDistance)
float wormholeWorldDistance(WormholeMouth m, float ell) {
    float span = abs(ell);
    if (span >= m.ellR) return m.R + (span - m.ellR);
    return m.rho + (m.R - m.rho) * span / m.ellR;
}

float wormholeEllOfDistance(WormholeMouth m, float distance) {
    if (distance >= m.R) return m.ellR + (distance - m.R);
    return m.ellR * (distance - m.rho) / (m.R - m.rho);
}

// CrossThroatDirection: a local direction on this side is mirror(n) on the other
vec3 wormholeMirror(vec3 v) {
    return vec3(v.x, v.y, -v.z);
}

int nearestMouth(vec3 p) {
    int best = -1;
    float bestDistance = 3.4e38;
    for (int i = 0; i < wormholeCount(); i++) {
        float d = distance(p, wormholeMouth(i).center);
        if (d < bestDistance) {
            bestDistance = d;
            best = i;
        }
    }
    return best;
}

// The universe (sky) of a world point: that of its nearest mouth (UniverseSky)
int universeAt(vec3 p) {
    int nearest = nearestMouth(p);
    return nearest < 0 ? 0 : wormholeMouth(nearest).sky;
}

// The first mouth whose lensing region the ray reaches; tEnter = 0 when the origin is inside one
bool nextWormhole(vec3 origin, vec3 dir, out int index, out float tEnter) {
    index = -1;
    tEnter = 3.4e38;
    for (int i = 0; i < wormholeCount(); i++) {
        WormholeMouth m = wormholeMouth(i);
        vec3 rel = origin - m.center;
        float dist2 = dot(rel, rel);
        if (dist2 < m.R * m.R) {
            index = i;
            tEnter = 0.0;
            return true;
        }
        float b = dot(rel, dir);
        float disc = b * b - (dist2 - m.R * m.R);
        if (b >= 0.0 || disc < 0.0) continue;
        float t = -b - sqrt(disc);
        if (t < tEnter) {
            tEnter = t;
            index = i;
        }
    }
    return index >= 0;
}

// World point at (ℓ, φ) of the orbital plane spanned by e1 (φ = 0) and e2; false on the far side of an unpaired mouth
bool wormholePoint(WormholeMouth m, float ell, float phi, vec3 e1, vec3 e2, out vec3 world) {
    vec3 u = cos(phi) * e1 + sin(phi) * e2;
    float d = wormholeWorldDistance(m, ell);
    if (ell >= 0.0) {
        world = m.center + m.frame * (u * d);
        return true;
    }
    if (m.pair < 0) {
        world = vec3(0.0);
        return false;
    }
    WormholeMouth p = wormholeMouth(m.pair);
    world = p.center + p.frame * (wormholeMirror(u) * d);
    return true;
}

// The ray (origin, dir) inside or at the edge of mouth k's lensing region, traced through it. Objects (spheres,
// meshes) on the way are tested along chords of the path in the world, on whichever side the ray is.
int traverseWormhole(int k, vec3 origin, vec3 dir, bool objects, inout vec3 colorValue, inout float alpha,
                     out vec3 newOrigin, out vec3 newDir, inout vec3 hitPoint, inout bool hitSolid, out vec3 objectColor) {
    WormholeMouth m = wormholeMouth(k);
    objects = objects && m.objectsNear;
    newOrigin = origin;
    newDir = dir;
    objectColor = vec3(0.0);
    mat3 toLocal = transpose(m.frame);
    vec3 p = toLocal * (origin - m.center);
    vec3 v = normalize(toLocal * dir);
    float d = length(p);
    vec3 e1 = d > 0.0 ? p / d : vec3(1.0, 0.0, 0.0);
    float nr = dot(v, e1);
    vec3 tangent = v - nr * e1;
    float nt = length(tangent);
    vec3 e2;
    if (nt > 1e-7) {
        e2 = tangent / nt;
    } else {
        vec3 helper = abs(e1.x) < 0.9 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 1.0, 0.0);
        e2 = normalize(cross(e1, helper));
        nt = 0.0;
    }

    // Light from the static observer here (E = 1): p_ℓ = cos, B = r sin of the angle to the outward radial
    float ell = max(wormholeEllOfDistance(m, max(d, m.rho)), 0.0);
    float r, dr;
    wormholeShape(m, ell, r, dr);
    float pEll = nr;
    float B = r * nt;
    float phi = 0.0;

    vec3 previous = origin;
    for (int i = 0; i < WORMHOLE_MAX_STEPS; i++) {
        g_stepCount++;
        if (abs(ell) >= m.ellR && ell * pEll >= 0.0) {
            wormholeShape(m, ell, r, dr);
            vec3 u = cos(phi) * e1 + sin(phi) * e2;
            vec3 t = -sin(phi) * e1 + cos(phi) * e2;
            vec3 velocity = pEll * u + (B / r) * t;
            float exitDistance = wormholeWorldDistance(m, ell) * 1.0001;
            if (ell > 0.0) {
                newOrigin = m.center + m.frame * (u * exitDistance);
                newDir = normalize(m.frame * velocity);
                return WH_THIS_SIDE;
            }
            vec3 localDir = wormholeMirror(velocity - 2.0 * dot(velocity, u) * u);
            if (m.pair < 0) {
                newDir = normalize(m.frame * localDir);
                g_universe = m.farSky;
                return WH_FAR_SKY;
            }
            WormholeMouth q = wormholeMouth(m.pair);
            newOrigin = q.center + q.frame * (wormholeMirror(u) * exitDistance);
            newDir = normalize(q.frame * localDir);
            g_universe = q.sky;
            return WH_PAIR;
        }

        // RK4 in (ℓ, p_ℓ, φ): dℓ = p_ℓ, dp_ℓ = B² r' / r³, dφ = B / r²
        // WormholeStep: a fraction of the scale over which r(ℓ) bends, at most WORMHOLE_STEP_ANGLE of swept angle
        float bendScale = max(abs(ell) - m.a, 0.0) + m.M + 0.01 * m.rho;
        float h = min(WORMHOLE_STEP_FRACTION * bendScale, WORMHOLE_STEP_ANGLE * r * r / max(abs(B), 1e-30 * r));
        float r1, d1, r2, d2, r3, d3, r4, d4;
        wormholeShape(m, ell, r1, d1);
        float kl1 = pEll, kp1 = B * B * d1 / (r1 * r1 * r1), kf1 = B / (r1 * r1);
        wormholeShape(m, ell + 0.5 * h * kl1, r2, d2);
        float kl2 = pEll + 0.5 * h * kp1, kp2 = B * B * d2 / (r2 * r2 * r2), kf2 = B / (r2 * r2);
        wormholeShape(m, ell + 0.5 * h * kl2, r3, d3);
        float kl3 = pEll + 0.5 * h * kp2, kp3 = B * B * d3 / (r3 * r3 * r3), kf3 = B / (r3 * r3);
        wormholeShape(m, ell + h * kl3, r4, d4);
        float kl4 = pEll + h * kp3, kp4 = B * B * d4 / (r4 * r4 * r4), kf4 = B / (r4 * r4);
        float ell0 = ell;
        ell += h / 6.0 * (kl1 + 2.0 * kl2 + 2.0 * kl3 + kl4);
        pEll += h / 6.0 * (kp1 + 2.0 * kp2 + 2.0 * kp3 + kp4);
        phi += h / 6.0 * (kf1 + 2.0 * kf2 + 2.0 * kf3 + kf4);
        wormholeShape(m, ell, r, dr);

        // Objects along the chord, unless it jumps through the throat or lies beyond an unpaired mouth
        if (objects && (ell0 >= 0.0) == (ell >= 0.0)) {
            vec3 here;
            if (wormholePoint(m, ell, phi, e1, e2, here)) {
                {
                    vec3 chord = here - previous;
                    float chordLength = length(chord);
                    if (chordLength > 0.0) {
                        if (segmentObjectHit(previous, chord / chordLength, chordLength, objectColor, hitPoint, hitSolid)) {
                            return WH_OBJECT;
                        }
                        foldLayers(g_layerAdd, g_layerTransmit, colorValue, alpha);
                    }
                }
                previous = here;
            }
        } else if (objects) {
            wormholePoint(m, ell, phi, e1, e2, previous);
        }
    }
    g_termination = TERM_STEPS;
    return WH_LOST;
}

// The tracer of the black holes and everything else, as selected by the transport
vec3 traceBlackHoles(vec3 origin, vec3 dir, out vec3 hitPoint, out bool hitSolid) {
    if (u_isPhysicallyAccurate == 1) return rk4RayMarching(origin, dir, hitPoint, hitSolid);
    return hybridRayTrace(origin, dir, hitPoint, hitSolid);
}

// A camera (or probe) ray through the scene: through the wormholes it meets, then on through the black-hole tracers
vec3 traceScene(vec3 origin, vec3 dir, out vec3 hitPoint, out bool hitSolid) {
    hitPoint = vec3(0.0);
    hitSolid = false;
    g_universe = universeAt(origin);
    if (wormholeCount() == 0) return traceBlackHoles(origin, dir, hitPoint, hitSolid);

    bool objects = (u_renderSpheres == 1 && u_numSpheres > 0) || u_numMeshInstances > 0 || traceThirdPerson();
    vec3 colorValue = vec3(0.0);
    float alpha = 1.0;
    for (int hop = 0; hop < WORMHOLE_MAX_HOPS; hop++) {
        int k;
        float tEnter;
        if (!nextWormhole(origin, dir, k, tEnter)) break;
        vec3 objectColor;
        if (objects && tEnter > 0.0) {
            if (segmentObjectHit(origin, dir, tEnter, objectColor, hitPoint, hitSolid)) {
                return colorValue + alpha * composeLayers(objectColor);
            }
            foldLayers(g_layerAdd, g_layerTransmit, colorValue, alpha);
        }
        origin += dir * tEnter;
        vec3 newOrigin, newDir;
        int fate = traverseWormhole(k, origin, dir, objects, colorValue, alpha, newOrigin, newDir, hitPoint, hitSolid, objectColor);
        if (fate == WH_OBJECT) return colorValue + alpha * composeLayers(objectColor);
        if (fate == WH_LOST) return colorValue;
        if (fate == WH_FAR_SKY) {
            g_termination = TERM_SKY;
            return colorValue + alpha * skyRadiance(newDir);
        }
        origin = newOrigin;
        dir = newDir;
    }
    vec3 behind = traceBlackHoles(origin, dir, hitPoint, hitSolid);
    return colorValue + alpha * behind;
}
