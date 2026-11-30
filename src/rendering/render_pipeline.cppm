export module MoleHole:Rendering.Pipeline;

import std;
import vulkan;
import glm;
import GPP;
import :Rendering.Frame;
import :Rendering.Camera;
import :Rendering.Settings;
import :Rendering.Accumulation;
import :Rendering.Meshes;
import :Rendering.MeshTrace;
import :Rendering.MeshScene;
import :Simulation.ObjectPaths;
import :Rendering.OrbitOverlays;
import :Rendering.BodyOrbits;

export namespace MoleHole
{
    struct RenderInputs
    {
        const GPP::Scene* Scene = nullptr;
        Camera ViewCamera;
        RenderSettings Settings;
        std::shared_ptr<GPP::PhysicsSimulationModule> Physics;
        std::uint64_t ObserverGuid = 0; // entity whose world line the camera rides (possessed scene camera), 0 = none
        std::uint64_t SceneKey = 0;
        std::uint64_t SceneId = 0; // constant while the same scene runs
        bool Interactive = true; // false: every frame is drawn, never skipped or accumulated (exports)
        // Lines in world metres drawn over the image like the other rasterised overlays (the ray inspector's path)
        std::vector<OverlaySegment> ExtraLines;
        // A/B split: the settings of the right side (ResolveCompareSettings); Settings.CompareSplit places the divider
        std::optional<RenderSettings> Compare;
    };

    // Tiles of StageView::Mosaic in reading order (shaders/blackhole_display.frag), with the GPU scopes (stage names)
    // whose time each tile shows
    struct MosaicTile
    {
        StageView Stage;
        std::string_view Label;
        std::array<std::string_view, 3> Scopes;
    };
    inline constexpr int kMosaicColumns = 3;
    inline constexpr int kMosaicRows = 2;
    inline constexpr std::array<MosaicTile, 6> kMosaicTiles{{
        {StageView::Traced, "Traced", {"Trace", "Accumulate", ""}},
        {StageView::BrightPass, "Bloom bright pass", {"", "", ""}},
        {StageView::Bloom, "Bloom", {"Bloom", "", ""}},
        {StageView::LensFlare, "Lens flare", {"LensFlare", "", ""}},
        {StageView::PostAdded, "Post added", {"Exposure", "Bloom", "LensFlare"}},
        {StageView::Final, "Final", {"Composite", "", ""}},
    }};

    struct MeshTraceFrame
    {
        bool Active = false; // the traced mesh kernel draws the meshes
        MeshSceneFrame Scene;
    };

    struct RenderResources
    {
        std::shared_ptr<GPP::Renderer> Renderer;
        std::shared_ptr<GPP::IFileSystem> FileSystem;
        std::shared_ptr<GPP::EventDispatcher> Dispatcher;
        std::shared_ptr<GPP::Logger> Logger;
        std::shared_ptr<MeshCache> Meshes;
        std::unique_ptr<MeshScene> Mesh;
        std::shared_ptr<GPP::VulkanDevice> Device;
        std::unique_ptr<GPP::VulkanCommandPool> UploadPool;

        std::shared_ptr<GPP::VulkanImage> BlackbodyLut;
        std::shared_ptr<GPP::VulkanImage> HrDiagramLut;
        std::shared_ptr<GPP::VulkanImage> Skybox;
        // The second sky of wormhole scenes (WormholeSecondSky), bound at 4; loaded on demand. The previous one is kept
        // until the next switch, so frames still in flight never sample a freed image.
        std::shared_ptr<GPP::VulkanImage> SkyboxSecond;
        std::shared_ptr<GPP::VulkanImage> SkyboxSecondRetired;
        std::string SkyboxSecondPath;
        std::shared_ptr<GPP::VulkanImage> DummyWhiteTexture;
        std::shared_ptr<GPP::TextureCache> Textures; // body maps (equirectangular), hot reloaded

        vk::Extent3D TraceExtent{0, 0, 0};
        std::unique_ptr<GPP::VulkanImage> RaytraceImage;
        std::unique_ptr<GPP::VulkanImage> BloomBrightImage;
        std::array<std::unique_ptr<GPP::VulkanImage>, 2> BloomBlurImages;
        std::unique_ptr<GPP::VulkanImage> LensFlareImage;
        std::unique_ptr<GPP::VulkanImage> ExposureImage; // 1x1, written by the Exposure stage
        std::unique_ptr<GPP::VulkanImage> HistoryImage;
        SignatureHasher Signature;
        AccumulationPlan Plan;
        mutable std::mutex PipelineMutex;
        mutable std::vector<std::weak_ptr<GPP::ShaderPipeline>> Pipelines;
        GPP::VulkanImage* BloomResult = nullptr;

        MeshTraceFrame MeshTrace;

        // Overlay lines of this frame, from OverlayGeometryStage: rasterised vertices (pos + colour, render units) and
        // the trails the integrated tracer draws lensed
        std::vector<float> OverlayVertices;
        TracedTrails Trails;
        std::uint64_t TrailsRevision{0};
        std::uint64_t TrailsHash{0};
        float TrailAngularHalfWidth{0.0f};
        bool TrailsActive{false};
    };

    struct RenderFrameContext
    {
        GPP::RenderGraph& Graph;
        RenderResources& Resources;
        const RenderInputs& Inputs;
        const RenderSettings& Settings;
        const RenderFrame& Frame;
        const Camera& ViewCamera;
        const GPP::Scene& Scene;
        GPP::RenderGraphHandle ColorTarget = GPP::kInvalidRenderGraphHandle;
        GPP::RenderGraphHandle DepthTarget = GPP::kInvalidRenderGraphHandle;
        vk::Format ColorFormat = vk::Format::eUndefined;
        vk::Format DepthFormat = vk::Format::eUndefined;
        vk::Extent3D DisplayExtent{0, 0, 0};
        vk::Extent3D TraceExtent{0, 0, 0};
        std::uint32_t GroupsX = 0;
        std::uint32_t GroupsY = 0;
    };

    class IRenderStage
    {
    public:
        virtual ~IRenderStage() = default;
        [[nodiscard]] virtual std::string_view Name() const = 0;
        [[nodiscard]] virtual bool Enabled(const RenderSettings&) const { return true; }
        [[nodiscard]] virtual bool EnabledFor(const RenderFrameContext& context) const { return Enabled(context.Settings); }
        // Draws over the final image in world space; left out while a pipeline stage view shows another image
        [[nodiscard]] virtual bool RasterOverlay() const { return false; }
        virtual void Record(RenderFrameContext& context) = 0;
        [[nodiscard]] virtual bool Ready() const { return true; }
        [[nodiscard]] virtual std::optional<std::string> Failure() const { return std::nullopt; }
    };

    class RenderPipeline
    {
    public:
        RenderPipeline(std::shared_ptr<GPP::Renderer> renderer, std::shared_ptr<GPP::IFileSystem> fileSystem,
                       std::shared_ptr<GPP::EventDispatcher> dispatcher, std::shared_ptr<GPP::Logger> logger,
                       std::shared_ptr<MeshCache> meshes);
        ~RenderPipeline();

        RenderPipeline(const RenderPipeline&) = delete;
        RenderPipeline& operator=(const RenderPipeline&) = delete;

        void Initialize();

        void RecordObjectPaths(const GPP::Scene& scene);
        void ClearObjectPaths();

        void Build(GPP::RenderGraph& graph, const RenderInputs& inputs);

        [[nodiscard]] bool AllStagesReady() const;
        [[nodiscard]] std::optional<std::string> FirstFailure() const;
        [[nodiscard]] const GPP::GpuCapabilities& Capabilities() const;
        [[nodiscard]] std::vector<std::string> LastRecordedStages() const;

        [[nodiscard]] RefinementStatus Refinement() const;

    private:
        // Records this pipeline's passes into the graph's primary targets. `keepWhenIdle`: a frame the planner would
        // skip is drawn anyway instead of discarding the graph (another pipeline's passes share it). Returns whether
        // passes were recorded.
        bool BuildSingle(GPP::RenderGraph& graph, const RenderInputs& inputs, bool keepWhenIdle);
        void BuildCompare(GPP::RenderGraph& graph, const RenderInputs& inputs);

        struct Impl;
        std::unique_ptr<Impl> m_Impl;
    };

    [[nodiscard]] inline vk::Extent3D ScaledTraceExtent(const vk::Extent3D display, const float scalePercent)
    {
        const float scale = std::clamp(scalePercent, 25.0f, 200.0f) / 100.0f;
        const auto scaled = [scale](const std::uint32_t value)
        {
            return std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<float>(value) * scale)));
        };
        return {scaled(display.width), scaled(display.height), display.depth};
    }

    [[nodiscard]] inline bool WantsTracedMeshes(const RenderSettings& settings) noexcept
    {
        return settings.RenderMeshes && settings.MeshDrawMode == MeshMode::Traced
               && settings.TransportMode != Transport::Straight;
    }

    enum class TraceKernel { Flat, Marcher, MarcherF64, MarcherMeshes, MarcherMeshesF64 };

    [[nodiscard]] inline TraceKernel SelectTraceKernel(const RenderSettings& settings, const bool f64Available,
                                                       const bool tracedMeshes = false)
    {
        if (settings.TransportMode == Transport::Straight) return TraceKernel::Flat;
        const bool f64 = settings.TransportMode == Transport::Integrated
                         && settings.GpuPrecision == GPP::Units::Precision::F64 && f64Available;
        if (tracedMeshes) return f64 ? TraceKernel::MarcherMeshesF64 : TraceKernel::MarcherMeshes;
        return f64 ? TraceKernel::MarcherF64 : TraceKernel::Marcher;
    }

    // Compute pipelines of the trace stage; each is compiled the first time a frame needs it
    struct TraceVariants
    {
        bool Flat = false;
        bool Marcher = false;
        bool MarcherF64 = false;
        bool Mesh = false;
        bool MeshF64 = false;
        bool Probe = false;
        bool ProbeF64 = false;
        bool Reduce = false;

        bool operator==(const TraceVariants&) const = default;
    };

    struct TraceDemand
    {
        bool F64Supported = false;
        bool MeshTraceSupported = false;
        bool SceneHasMeshes = false;
        bool ProbesWanted = false;
    };

    // Everything a frame with these settings must have compiled before it is complete. The plain marcher stays in
    // the set next to a mesh kernel: it draws the frames while mesh assets are still loading.
    [[nodiscard]] inline TraceVariants RequiredTraceVariants(const RenderSettings& settings, const TraceDemand& demand)
    {
        const bool meshes = demand.MeshTraceSupported && demand.SceneHasMeshes && WantsTracedMeshes(settings);
        const auto kernel = SelectTraceKernel(settings, demand.F64Supported, meshes);
        TraceVariants variants;
        switch (kernel)
        {
        case TraceKernel::Flat: variants.Flat = true; break;
        case TraceKernel::Marcher: variants.Marcher = true; break;
        case TraceKernel::MarcherF64: variants.MarcherF64 = true; break;
        case TraceKernel::MarcherMeshes: variants.Marcher = variants.Mesh = true; break;
        case TraceKernel::MarcherMeshesF64: variants.MarcherF64 = variants.MeshF64 = true; break;
        }
        if (demand.ProbesWanted && kernel != TraceKernel::Flat)
        {
            const bool f64 = kernel == TraceKernel::MarcherF64 || kernel == TraceKernel::MarcherMeshesF64;
            variants.Probe = !f64;
            variants.ProbeF64 = f64;
            variants.Reduce = true;
        }
        return variants;
    }
}
