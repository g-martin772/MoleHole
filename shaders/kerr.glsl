// Null geodesics of the Kerr–Newman family in Boyer–Lindquist coordinates (G = c = 1), and of Bronnikov's regular
// magnetic black hole. Schwarzschild (a = Q = 0), Kerr (Q = 0) and Reissner–Nordström (a = 0) are special cases; the
// host zeroes a / Q according to the selected metric and precomputes r+ and the ISCO (src/rendering/metric.cppm).
// Bronnikov is Kerr–Newman with a = Q = 0 and M replaced by the mass function m(r) in Delta; its photons follow the
// effective metric of nonlinear electrodynamics, the angular part of the Hamiltonian scaled by h(r).
// The integration runs in `real` (double with GPP_PRECISION_F64). Background and sources:
// docs/notes/metric_rendering.md, docs/notes/bronnikov.md

struct Spacetime {
    real M;
    real a;
    real Q;
    real g;     // Bronnikov's magnetic charge; 0 for Kerr–Newman
    bool ned;   // photons on the NED effective metric (g > 0 and spacetime.ned_photons)
    real rPlus; // where rays stop: r+, or for a horizonless Bronnikov object its NED optical boundary or core radius
    real rMinus; // r- = 2M - r+, both roots of Delta (Kerr–Newman only)
    real rIsco;
};

Spacetime spacetimeOf(BlackHoleData bh, vec4 dropped) {
    Spacetime st;
    st.M = real(bh.mass);
    st.a = (real(bh.spin) + real(dropped.x)) * st.M;
    bool magnetic = dropped.z > 0.5f;
    st.Q = magnetic ? real(0.0) : real(bh.charge) * st.M;
    st.g = magnetic ? real(bh.charge) * st.M : real(0.0);
    st.ned = st.g > real(0.0) && u_spacetimeOptions.x > 0.5f;
    st.rPlus = real(bh.horizonRadius) + real(dropped.y);
    st.rMinus = real(2.0) * st.M - st.rPlus;
    st.rIsco = real(bh.iscoRadius);
    return st;
}

// Bronnikov's mass function m(r) = M (1 - tanh s), s = g^2 / (2 M r), and m'(r); with e = exp(-2s),
// 1 - tanh s = 2e / (1 + e) and sech^2 s = 4e / (1 + e)^2 keep their precision in the core (MassFunction).
void bronnikovMass(Spacetime st, real r, out real m, out real dm) {
    real s = st.g * st.g / (real(2.0) * st.M * r);
    real e = rexp(real(-2.0) * s);
    real sech2 = real(4.0) * e / rsq(real(1.0) + e);
    m = st.M * real(2.0) * e / (real(1.0) + e);
    dm = st.M * s * sech2 / r;
}

// Delta = r^2 - 2Mr + a^2 + Q^2 factored as (r - r+)(r - r-): the expanded form cancels catastrophically near the
// horizon of a near-extremal hole (r - M ~ 1e-5 M), the factored one keeps the relative precision of r - r+.
// Bronnikov: r^2 - 2 m(r) r. HorizonDelta in src/rendering/metric.cppm; docs/notes/near_extremal.md
real horizonDelta(Spacetime st, real r) {
    if (st.g > real(0.0)) {
        real m, dm;
        bronnikovMass(st, r, m, dm);
        return r * r - real(2.0) * m * r;
    }
    return (r - st.rPlus) * (r - st.rMinus);
}

real horizonDeltaDerivative(Spacetime st, real r) {
    if (st.g > real(0.0)) {
        real m, dm;
        bronnikovMass(st, r, m, dm);
        return real(2.0) * r - real(2.0) * m - real(2.0) * r * dm;
    }
    return real(2.0) * r - real(2.0) * st.M;
}

// NED factor h on the angular part of the photon Hamiltonian and dh/dr (NedAngularFactor in
// src/rendering/metric.cppm): h = 1 + s (3 s T^2 - s - 5 T) / (2 (2 - s T)), T = tanh s; 1 without NED.
void nedFactor(Spacetime st, real r, out real h, out real dh) {
    h = real(1.0);
    dh = real(0.0);
    if (!st.ned) return;
    real s = st.g * st.g / (real(2.0) * st.M * r);
    real e = rexp(real(-2.0) * s);
    real t = (real(1.0) - e) / (real(1.0) + e);
    real sech2 = real(4.0) * e / rsq(real(1.0) + e);
    real n = s * (real(3.0) * s * t * t - s - real(5.0) * t);
    real d = real(2.0) * (real(2.0) - s * t);
    real dn = (real(3.0) * s * t * t - s - real(5.0) * t)
            + s * (real(3.0) * t * t + real(6.0) * s * t * sech2 - real(1.0) - real(5.0) * sech2);
    real dd = real(-2.0) * (t + s * sech2);
    h = real(1.0) + n / d;
    dh = -(dn * d - n * dd) / (d * d) * s / r;
}

// Rays closer to the horizon than this are captured: 1% of the horizon's distance from r = M (0.01 M for
// Schwarzschild, as before), so a near-extremal hole's throat (Miller's orbit at r - M = 3.7e-5 M) stays reachable.
real captureMargin(Spacetime st) {
    return real(0.01) * max(st.rPlus - st.M, real(1e-5) * st.M);
}

real safeSin(real s) {
    return abs(s) < real(1e-4) ? (s < real(0.0) ? real(-1e-4) : real(1e-4)) : s;
}

// Local frame of a hole: columns X, Y, Z with Z along the spin axis, right-handed so that +phi is the
// direction of rotation. world = F * local, local = transpose(F) * world.
mat3 spinFrame(vec3 spinAxis) {
    vec3 z = normalize(spinAxis);
    vec3 helper = abs(z.y) < 0.99f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f);
    vec3 x = normalize(cross(helper, z));
    vec3 y = cross(z, x);
    return mat3(x, y, z);
}

// Boyer–Lindquist (r, theta, phi) <-> local Cartesian. For a != 0 these are oblate spheroidal coordinates;
// plain spherical coordinates would put the camera at the wrong r.
rvec3 cartesianToBL(rvec3 p, real a) {
    real a2 = a * a;
    real w = dot(p, p) - a2;
    real r2 = real(0.5) * (w + sqrt(w * w + real(4.0) * a2 * p.z * p.z));
    real r = sqrt(max(r2, real(1e-12)));
    real theta = racos(clamp(p.z / r, real(-1.0), real(1.0)));
    real phi = ratan2(p.y, p.x);
    return rvec3(r, theta, phi);
}

vec3 blToCartesian(real r, real theta, real phi, real a) {
    real s, ct, sp, cp;
    rsincos_pair(theta, s, ct);
    rsincos_pair(phi, sp, cp);
    real rho = sqrt(r * r + a * a);
    return vec3(rvec3(rho * s * cp, rho * s * sp, r * ct));
}

// Orthonormal directions of increasing r, theta, phi (they are mutually orthogonal in flat space).
void blBasis(real r, real theta, real phi, real a, out vec3 er, out vec3 eTheta, out vec3 ePhi) {
    real s, ct, sp, cp;
    rsincos_pair(theta, s, ct);
    rsincos_pair(phi, sp, cp);
    real rho = sqrt(r * r + a * a);
    er = normalize(vec3(rvec3(r / rho * s * cp, r / rho * s * sp, ct)));
    eTheta = normalize(vec3(rvec3(rho * ct * cp, rho * ct * sp, -r * s)));
    ePhi = vec3(rvec3(-sp, cp, real(0.0)));
}

// Velocity of a Boyer–Lindquist trajectory expressed in the hole's local Cartesian frame.
vec3 blVelocityToCartesian(real r, real theta, real phi, real a, real dr, real dtheta, real dphi) {
    real s, ct, sp, cp;
    rsincos_pair(theta, s, ct);
    rsincos_pair(phi, sp, cp);
    real rho = sqrt(r * r + a * a);
    rvec3 dR = rvec3(r / rho * s * cp, r / rho * s * sp, ct);
    rvec3 dTheta = rvec3(rho * ct * cp, rho * ct * sp, -r * s);
    rvec3 dPhi = rvec3(-rho * s * sp, rho * s * cp, real(0.0));
    return vec3(dr * dR + dtheta * dTheta + dphi * dPhi);
}

// Covariant t/phi block of the metric at (r, theta); the rr and thetatheta parts are Sigma/Delta and Sigma.
void metricTPhi(Spacetime st, real r, real theta, out real gtt, out real gtphi, out real gphiphi) {
    real s, ct;
    rsincos_pair(theta, s, ct);
    s = safeSin(s);
    real a2 = st.a * st.a, s2 = s * s;
    real Sigma = r * r + a2 * ct * ct;
    real Delta = horizonDelta(st, r);
    real A = rsq(r * r + a2) - Delta * a2 * s2;
    gtt = -(Delta - a2 * s2) / Sigma;
    gtphi = -st.a * s2 * (r * r + a2 - Delta) / Sigma;
    gphiphi = A * s2 / Sigma;
}

// Lapse alpha and frame-dragging rate omega of the zero-angular-momentum observer (ZAMO).
void zamo(Spacetime st, real r, real theta, out real alpha, out real omega) {
    real s, ct;
    rsincos_pair(theta, s, ct);
    s = safeSin(s);
    real a2 = st.a * st.a;
    real Sigma = r * r + a2 * ct * ct;
    real Delta = horizonDelta(st, r);
    real A = rsq(r * r + a2) - Delta * a2 * s * s;
    alpha = sqrt(max(Sigma * Delta / A, real(0.0)));
    omega = st.a * (real(2.0) * st.M * r - st.Q * st.Q) / A;
}

// Largest coordinate speed |dr/dlambda| a photon of (E, L) can have at (r, theta): the one moving radially in the local
// ZAMO frame, sqrt(Delta / Sigma) times its local energy (E - omega L) / alpha = sqrt(A) |E - omega L| / Sigma.
// About E far from the hole, but tiny in a near-extremal throat, where a photon launched with unit local energy
// needs ~1/v steps of a fixed affine size to climb out (docs/notes/local_frames.md).
real radialSpeedScale(Spacetime st, real r, real theta, real E, real L) {
    real s, ct;
    rsincos_pair(theta, s, ct);
    s = safeSin(s);
    real a2 = st.a * st.a;
    real Sigma = r * r + a2 * ct * ct;
    real A = rsq(r * r + a2) - horizonDelta(st, r) * a2 * s * s;
    real omega = st.a * (real(2.0) * st.M * r - st.Q * st.Q) / A;
    return sqrt(A) * abs(E - omega * L) / Sigma;
}

// Hamiltonian H = K / (2 Sigma) in Carter's separated form with p_t = -E and p_phi = L conserved:
//   K = Delta p_r^2 + h (p_theta^2 + (L / sin(theta) - a E sin(theta))^2) - ((r^2 + a^2) E - a L)^2 / Delta
// h = 1 except on the NED effective metric (nedFactor). State y = (r, theta, p_r, p_theta); phi is integrated
// alongside for the disk and the exit direction.
void geodesicRhs(Spacetime st, real E, real L, rvec4 y, out rvec4 dy, out real dphi, out real K) {
    real r = y.x, pr = y.z, pth = y.w;
    real a = st.a, a2 = a * a;
    real s, ct;
    rsincos_pair(y.y, s, ct);
    s = safeSin(s);

    real Sigma = r * r + a2 * ct * ct;
    real Delta = horizonDelta(st, r);
    real P = (r * r + a2) * E - a * L;
    real T = L / s - a * E * s;
    real hAng, dhAng;
    nedFactor(st, r, hAng, dhAng);
    real angular = pth * pth + T * T;
    K = Delta * pr * pr + hAng * angular - P * P / Delta;

    real dDelta = horizonDeltaDerivative(st, r);
    real dP = real(2.0) * r * E;
    real Kr = dDelta * pr * pr + dhAng * angular - (real(2.0) * P * dP * Delta - P * P * dDelta) / (Delta * Delta);
    real Ktheta = hAng * real(2.0) * T * (-L * ct / (s * s) - a * E * ct);
    real SigmaR = real(2.0) * r;
    real SigmaTheta = real(-2.0) * a2 * ct * s;

    dy.x = Delta * pr / Sigma;
    dy.y = hAng * pth / Sigma;
    dy.z = real(-0.5) * (Kr - K * SigmaR / Sigma) / Sigma;
    dy.w = real(-0.5) * (Ktheta - K * SigmaTheta / Sigma) / Sigma;
    dphi = (hAng * T / s + a * P / Delta) / Sigma;
}

// k1 / f1 are the derivatives at y, already evaluated by the caller to choose the step size.
void geodesicStep(Spacetime st, real E, real L, inout rvec4 y, inout real phi, real h, rvec4 k1, real f1) {
    rvec4 k2, k3, k4;
    real f2, f3, f4, K;
    geodesicRhs(st, E, L, y + real(0.5) * h * k1, k2, f2, K);
    geodesicRhs(st, E, L, y + real(0.5) * h * k2, k3, f3, K);
    geodesicRhs(st, E, L, y + h * k3, k4, f4, K);
    y += (h / real(6.0)) * (k1 + real(2.0) * k2 + real(2.0) * k3 + k4);
    phi += (h / real(6.0)) * (f1 + real(2.0) * f2 + real(2.0) * f3 + f4);
}

// Photon momentum seen by a ZAMO at (r, theta) travelling along the unit local direction n (components
// along e_r, e_theta, e_phi), normalised to unit energy in that frame. Exactly null by construction.
// On the NED effective metric light is anisotropic, w^2 = k_r^2 + h (k_theta^2 + k_phi^2): n is the ray (group
// velocity, what the pixel sees), the wave vector is k = c (n_r, n_theta / h, n_phi / h) (MakePhotonFromZamoDirection).
void launchPhoton(Spacetime st, real r, real theta, vec3 n, out real E, out real L, out real pr, out real pth) {
    real s, ct;
    rsincos_pair(theta, s, ct);
    s = safeSin(s);
    real a2 = st.a * st.a;
    real Sigma = r * r + a2 * ct * ct;
    real Delta = horizonDelta(st, r);
    real A = rsq(r * r + a2) - Delta * a2 * s * s;
    real alpha, omega;
    zamo(st, r, theta, alpha, omega);

    rvec3 k = rvec3(n);
    if (st.ned) {
        real hAng, dhAng;
        nedFactor(st, r, hAng, dhAng);
        hAng = max(hAng, real(1e-6));
        real c = real(1.0) / sqrt(k.x * k.x + (k.y * k.y + k.z * k.z) / hAng);
        k = rvec3(c * k.x, c * k.y / hAng, c * k.z / hAng);
    }

    L = sqrt(A / Sigma) * abs(s) * k.z;
    E = alpha + omega * L;
    pr = sqrt(Sigma / Delta) * k.x;
    pth = sqrt(Sigma) * k.y;
}

// Aberration and Doppler shift between co-located frames (BoostPhoton in src/physics/observer.cppm). k is the
// photon's unit propagation direction in a frame moving with velocity v through the target frame; returns its
// direction in the target frame and energyRatio = eps_target / eps_source = gamma (1 + v . k).
// (gamma - 1) / v^2 is written as gamma^2 / (gamma + 1), which does not cancel at low speed.
void boostPhoton(vec3 v, vec3 k, out vec3 kTarget, out float energyRatio) {
    float gamma = inversesqrt(max(1.0f - dot(v, v), 1e-12f));
    float along = dot(v, k);
    energyRatio = gamma * (1.0f + along);
    kTarget = (k + (gamma * gamma / (gamma + 1.0f) * along + gamma) * v) / energyRatio;
}

// Angular velocity of a prograde circular equatorial orbit at radius r (see ProgradeOrbitalFrequency).
real keplerOmega(Spacetime st, real r) {
    real a = st.a;
    real m = st.M, dm = real(0.0);
    if (st.g > real(0.0)) bronnikovMass(st, r, m, dm);
    real df = real(2.0) * dm / r + (real(2.0) * st.Q * st.Q - real(2.0) * m * r) / (r * r * r);
    real dgtt = df;
    real dgtphi = -a * df;
    real dgphiphi = real(2.0) * r + a * a * df;
    return (-dgtphi + sqrt(max(dgtphi * dgtphi - dgtt * dgphiphi, real(0.0)))) / dgphiphi;
}

// Frequency ratio g = nu_observed / nu_emitted for disk gas on circular orbits, relative to the ZAMO the
// photon was launched from (unit energy there). gTotal contains gravitational shift, Doppler shift and
// frame dragging; alphaEmitter is the lapse at the emitter for splitting off the gravitational part.
void diskRedshift(Spacetime st, real r, real theta, real E, real L, out float gTotal, out float alphaEmitter) {
    real gtt, gtphi, gphiphi;
    metricTPhi(st, r, theta, gtt, gtphi, gphiphi);
    real alpha, omegaZamo;
    zamo(st, r, theta, alpha, omegaZamo);

    real omega = keplerOmega(st, r);
    real norm = -(gtt + real(2.0) * gtphi * omega + gphiphi * omega * omega);
    if (!(norm > real(1e-6))) {
        // No timelike circular orbit here (off-plane or too close); co-rotate with the local ZAMO instead.
        omega = omegaZamo;
        norm = -(gtt + real(2.0) * gtphi * omega + gphiphi * omega * omega);
    }
    real ut = inversesqrt(max(norm, real(1e-12)));
    gTotal = float(real(1.0) / max(ut * (E - omega * L), real(1e-6)));
    alphaEmitter = float(alpha);
}
