// std140-compatible:
// MoleHole::RaytraceParamsGpu (src/rendering/render_data.cppm)
struct BlackHoleData
{
    vec3 position;
    float mass;
    vec3 spinAxis;
    float spin;          // a / M of the active metric (clamped on the host)
    float charge;        // Q / M of the active metric, or g / M of a Bronnikov hole (u_holePrecision.z = 1)
    float horizonRadius; // where rays stop: outer horizon r+ (PhotonCaptureRadius)
    float iscoRadius;    // prograde innermost stable circular orbit
    float massSolar;     // physical mass in solar masses
};

struct SphereData
{
    vec3 position;
    float radius;
    vec4 color;
    float mass;
    float emissive;      // 1 = Star: color is the radiance at the disc centre
    float limbDarkening;
    float _pad2;
};
