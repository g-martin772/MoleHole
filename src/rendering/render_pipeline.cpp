module;
#include <cstddef>
#include <gpp/profile.h>
module MoleHole;

import :Rendering.Pipeline;
import :Rendering.Data;
import :Rendering.DebugLegend;
import :Rendering.MeshTrace;
import :Rendering.Culling;
import :Rendering.Exposure;
import :Rendering.Lut;
import :Simulation.Components;
import :Simulation.Wormholes;
import :Rendering.OrbitOverlays;
import :Rendering.BodyOrbits;
import std;
import vulkan;
import glm;
import GPP;

using namespace GPP;

namespace MoleHole
{
    namespace
    {
        constexpr float kGravityGridPlaneY = -5.0f;
        constexpr float kGravityGridPlaneSize = 200.0f;
        constexpr int kGravityGridResolution = 256;
        constexpr float kGravityGridCellSize = 2.0f;
        constexpr float kGravityGridLineThickness = 0.03f;

        vk::ImageUsageFlags StorageSampledUsage()
        {
            return vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
        }

        VulkanImageSpecification MakeComputeTargetSpec(vk::Extent3D extent, std::string debugName)
        {
            return VulkanImageSpecification{
                .extent = extent,
                .format = vk::Format::eR32G32B32A32Sfloat,
                .usage = StorageSampledUsage(),
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .createSampler = true,
                .samplerFilter = vk::Filter::eLinear,
                .samplerAddressMode = vk::SamplerAddressMode::eClampToEdge,
                .debugName = std::move(debugName)
            };
        }

        // The shared PBR includes live in gpp; pipelines resolve quoted includes against these directories too
        ShaderCompileOptions ShaderIncludeOptions(const RenderResources& res)
        {
            ShaderCompileOptions options;
            auto pbrDirectory = res.FileSystem->ResolvePath("dependencies/gpp/shaders/pbr");
            if (std::error_code error; !std::filesystem::exists(pbrDirectory, error))
            {
                pbrDirectory = res.FileSystem->ResourceDir() / "shaders" / "pbr";
            }
            options.includeDirectories.push_back(std::move(pbrDirectory));
            return options;
        }

        void RegisterPipeline(const RenderResources& res, const std::shared_ptr<ShaderPipeline>& pipeline)
        {
            std::scoped_lock lock(res.PipelineMutex);
            res.Pipelines.push_back(pipeline);
        }

        void HashPipelines(SignatureHasher& hasher, const RenderResources& res)
        {
            std::scoped_lock lock(res.PipelineMutex);
            std::erase_if(res.Pipelines, [](const auto& weak) { return weak.expired(); });
            for (const auto& weak : res.Pipelines)
            {
                if (const auto pipeline = weak.lock())
                {
                    hasher.Pointer(pipeline.get());
                    hasher.Pointer(pipeline->GetPipeline().get());
                    hasher.Value(pipeline->GetCompilationProgress().generation);
                }
            }
        }

        void HashMeshFrame(SignatureHasher& hasher, const MeshSceneFrame& frame)
        {
            hasher.Value(frame.HasTlas);
            hasher.Value(frame.InstanceCount);
            hasher.Value(frame.Bounds);
            for (const auto& draw : frame.Draws)
            {
                hasher.Value(draw.Model);
                hasher.Value(draw.MaterialIndex);
                hasher.Pointer(draw.Primitive);
            }
            hasher.Bytes(&frame.Lighting.Lights, frame.Lighting.Lights.UsedBytes());
            hasher.Value(frame.Lighting.Params);
            if (frame.Textures)
            {
                for (const auto& info : *frame.Textures)
                {
                    hasher.Value(static_cast<VkSampler>(info.sampler));
                    hasher.Value(static_cast<VkImageView>(info.imageView));
                }
            }
        }

        std::shared_ptr<ShaderPipeline> MakeComputePipeline(const RenderResources& res, std::string fileName,
                                                            std::unordered_map<std::string, std::string> defines = {})
        {
            auto pipeline = std::make_shared<ShaderPipeline>(
                res.Device,
                VulkanPipelineSpecification{},
                ShaderPipelineDescription{
                    .compute = ShaderSource{
                        .path = res.FileSystem->ResolveAssetPath("shaders", fileName),
                        .stage = ShaderStage::Compute,
                        .defines = std::move(defines)
                    },
                    .compileOptions = ShaderIncludeOptions(res),
                    .enableHotReload = true
                },
                res.FileSystem, res.Dispatcher, res.Logger);
            if (!pipeline->StartOnRenderThread())
            {
                res.Logger->Error("RenderPipeline: failed to compile compute shader '{}'", fileName);
            }
            RegisterPipeline(res, pipeline);
            return pipeline;
        }

        std::shared_ptr<ShaderPipeline> MakeRasterPipeline(const RenderResources& res, vk::Format colorFormat,
                                                           vk::Format depthFormat, bool blending,
                                                           vk::PrimitiveTopology topology, std::string vertex,
                                                           std::string fragment, const char* what,
                                                           std::unordered_map<std::string, std::string> defines = {})
        {
            auto pipeline = std::make_shared<ShaderPipeline>(
                res.Device,
                VulkanPipelineSpecification{
                    .colorFormat = colorFormat,
                    .depthFormat = depthFormat,
                    .enableBlending = blending,
                    .cullMode = vk::CullModeFlagBits::eNone,
                    .topology = topology
                },
                ShaderPipelineDescription{
                    .vertex = ShaderSource{
                        .path = res.FileSystem->ResolveAssetPath("shaders", vertex),
                        .stage = ShaderStage::Vertex
                    },
                    .fragment = ShaderSource{
                        .path = res.FileSystem->ResolveAssetPath("shaders", fragment),
                        .stage = ShaderStage::Fragment,
                        .defines = std::move(defines)
                    },
                    .compileOptions = ShaderIncludeOptions(res),
                    .enableHotReload = true
                },
                res.FileSystem, res.Dispatcher, res.Logger);
            if (!pipeline->StartOnRenderThread())
            {
                res.Logger->Error("RenderPipeline: failed to compile {} shader", what);
            }
            RegisterPipeline(res, pipeline);
            return pipeline;
        }

        bool Compiled(const std::shared_ptr<ShaderPipeline>& pipeline)
        {
            return pipeline && pipeline->GetPipeline();
        }

        std::optional<std::string> CompileFailure(std::string_view stage,
                                                  std::initializer_list<const std::shared_ptr<ShaderPipeline>*> pipelines)
        {
            for (const auto* pipeline : pipelines)
            {
                if (!*pipeline || (*pipeline)->GetPipeline()) continue;
                if ((*pipeline)->GetCompilationProgress().state == ShaderCompilationState::Failed)
                    return std::format("{} shader failed to compile: {}", stage, (*pipeline)->LastError());
            }
            return std::nullopt;
        }

        void CreateOrResize(RenderResources& res, std::unique_ptr<VulkanImage>& image, vk::Extent3D extent,
                            std::string debugName)
        {
            if (!image)
            {
                image = std::make_unique<VulkanImage>(res.Device, MakeComputeTargetSpec(extent, std::move(debugName)),
                                                      res.Logger);
            }
            else
            {
                image->Resize(extent);
            }
            ImmediateSubmit(*res.UploadPool, res.Device->GetBackgroundQueue(), [&](const vk::CommandBuffer cmd)
            {
                TransitionImageLayout(cmd, image->GetImage(), vk::Format::eR32G32B32A32Sfloat,
                                      vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
            });
        }

        struct DebugLines
        {
            std::shared_ptr<ShaderPipeline> Pipeline;
            vk::Format ColorFormat{vk::Format::eUndefined};
            std::deque<std::shared_ptr<VulkanBuffer>> Retired;
            static constexpr std::size_t kMaxRetired = 3;

            void EnsurePipeline(const RenderResources& res, vk::Format colorFormat)
            {
                if (Pipeline && ColorFormat == colorFormat) return;
                Pipeline = MakeRasterPipeline(res, colorFormat, vk::Format::eUndefined, false,
                                              vk::PrimitiveTopology::eLineList, "physics_debug_line.vert",
                                              "physics_debug_line.frag", "debug line");
                ColorFormat = colorFormat;
            }

            void Retire(std::unique_ptr<VulkanBuffer> oldBuffer)
            {
                if (!oldBuffer) return;
                Retired.push_back(std::shared_ptr<VulkanBuffer>(std::move(oldBuffer)));
                while (Retired.size() > kMaxRetired) Retired.pop_front();
            }

            void Upload(const RenderResources& res, std::unique_ptr<VulkanBuffer>& buffer,
                        const std::vector<float>& vertices)
            {
                const auto byteSize = static_cast<vk::DeviceSize>(vertices.size() * sizeof(float));
                if (!buffer || buffer->GetSize() < byteSize)
                {
                    Retire(std::move(buffer));
                    buffer = std::make_unique<VulkanBuffer>(res.Device, MakeVertexBufferSpecification(byteSize, true),
                                                            res.Logger);
                }
                buffer->Upload(vertices.data(), byteSize);
            }
        };

        // The camera's motion when it is not the ZAMO and the tracer renders it (Integrated transport); rasterised
        // overlays use it to stay on the aberrated image (AberrateForCamera).
        std::optional<CameraObserverFrame> MovingCameraObserver(const RenderFrameContext& ctx)
        {
            if (ctx.Settings.TransportMode != Transport::Integrated) return std::nullopt;
            return FindCameraObserver(ctx.Scene, static_cast<std::int32_t>(ctx.Settings.Solution),
                                      static_cast<ObserverKind>(ctx.Settings.Observer),
                                      static_cast<OrbitDirection>(ctx.Settings.ObserverOrbit), ctx.ViewCamera.GetPosition(),
                                      ctx.Inputs.ObserverGuid);
        }

        void RecordLinePass(RenderFrameContext& ctx, std::string name, const DebugLines& lines,
                            const VulkanBuffer* buffer, std::uint32_t vertexCount)
        {
            const glm::mat4 viewProjection = ctx.ViewCamera.GetViewProjectionMatrix(ctx.Frame);
            ctx.Graph.AddGraphicsPass(
                std::move(name), {}, {},
                {RenderGraphAttachment{.Handle = ctx.ColorTarget, .LoadOp = vk::AttachmentLoadOp::eLoad}},
                std::nullopt,
                [pipelineHolder = lines.Pipeline, buffer, vertexCount, viewProjection](const vk::CommandBuffer cmd,
                                                                                       RenderGraph&)
                {
                    const auto pipeline = pipelineHolder->GetPipeline();
                    if (!pipeline) return;
                    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->GetPipeline());
                    cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eVertex, 0, sizeof(glm::mat4),
                                      &viewProjection);
                    BindVertexBuffer(cmd, buffer->GetBuffer());
                    cmd.draw(vertexCount, 1, 0, 0);
                });
        }

        bool MeshTraceSupported(const GpuCapabilities& caps)
        {
            return caps.RayQuery && caps.AccelerationStructure && caps.DescriptorIndexing;
        }

        struct TracedMeshBindings
        {
            bool Active = false;
            vk::AccelerationStructureKHR Tlas{};
            vk::Buffer Instances{};
            vk::Buffer Materials{};
            vk::Buffer Lights{};
            vk::Buffer LightParams{};
            vk::Buffer Dfg{};
            std::shared_ptr<const std::vector<vk::DescriptorImageInfo>> Textures;
        };

        // Defines of the PBR material library for a pass: texture table size, descriptor indexing, shadow rays
        std::unordered_map<std::string, std::string> MeshShaderDefines(const GpuCapabilities& caps, const std::uint32_t textureCapacity,
                                                                         const bool shadows)
        {
            auto defines = PbrShaderDefines(caps, textureCapacity);
            if (shadows) defines.emplace("MESH_SHADOWS", "1");
            return defines;
        }

        // Everything the tracer kernels read, shared by the camera trace and the body probes
        struct TraceBindings
        {
            RenderResources* Res = nullptr;
            VulkanBuffer* Params = nullptr;
            std::array<VulkanBuffer*, 4> Trails{};
            VulkanBuffer* Bodies = nullptr;
            VulkanBuffer* Lighting = nullptr;
            VulkanBuffer* Lights = nullptr;
            std::array<const VulkanImage*, kBodyTextureSlots> BodyTextures{};
            TracedMeshBindings Meshes;
        };

        [[nodiscard]] std::string TraceCostKey(const RenderFrameContext& ctx, const int kernel)
        {
            return RenderWorkloadKey(ctx.Settings, ctx.Scene.Metadata().Name, std::format("kernel{}", kernel));
        }

        [[nodiscard]] std::string ProbeCostKey(const RenderFrameContext& ctx, const bool f64)
        {
            return RenderWorkloadKey(ctx.Settings, ctx.Scene.Metadata().Name, f64 ? "probe-f64" : "probe");
        }

        // Binding 0 is the kernel's output: the trace image for the camera, the probe image for the probes.
        // Layout (shaders): 1 params, 2-5 sky, LUTs and the second (wormhole) sky at 4, 6-12 traced meshes, 13-16 trails, 17-20 bodies.
        void WriteTraceSet(const TraceBindings& b, const ShaderPipeline& shader, const vk::DescriptorSet set,
                           const vk::ImageView output)
        {
            const auto* res = b.Res;
            DescriptorSetWriter writer(res->Device->GetDevice());
            writer.WriteStorageImage(set, 0, output).WriteUniformBuffer(set, 1, b.Params->GetBuffer());
            const auto bindings = shader.GetReflection().descriptorBindings;
            const auto has = [&bindings](const std::uint32_t binding)
            {
                return std::ranges::any_of(bindings, [binding](const auto& d) { return d.set == 0 && d.binding == binding; });
            };
            const auto* secondSky = res->SkyboxSecond ? res->SkyboxSecond.get() : res->Skybox.get();
            const std::array<const VulkanImage*, 4> samplers{res->Skybox.get(), res->BlackbodyLut.get(), secondSky,
                                                             res->HrDiagramLut.get()};
            for (std::uint32_t binding = 2; binding < 6; ++binding)
            {
                const auto* image = samplers[binding - 2];
                if (!has(binding) || !image) continue;
                writer.WriteCombinedImageSampler(set, binding, image->GetImageView(), image->GetSampler());
            }
            if (b.Meshes.Active)
            {
                if (has(6)) writer.WriteAccelerationStructure(set, 6, b.Meshes.Tlas);
                if (has(7)) writer.WriteStorageBuffer(set, 7, b.Meshes.Instances);
                if (has(8)) writer.WriteCombinedImageSamplers(set, 8, *b.Meshes.Textures);
                if (has(9)) writer.WriteStorageBuffer(set, 9, b.Meshes.Materials);
                if (has(10)) writer.WriteStorageBuffer(set, 10, b.Meshes.Lights);
                if (has(11)) writer.WriteUniformBuffer(set, 11, b.Meshes.LightParams);
                if (has(12)) writer.WriteStorageBuffer(set, 12, b.Meshes.Dfg);
            }
            for (std::uint32_t binding = 13; binding < 17; ++binding)
            {
                if (has(binding)) writer.WriteStorageBuffer(set, binding, b.Trails[binding - 13]->GetBuffer());
            }
            if (has(17)) writer.WriteStorageBuffer(set, 17, b.Bodies->GetBuffer());
            std::array<vk::DescriptorImageInfo, kBodyTextureSlots> bodyImages;
            if (has(18))
            {
                for (std::size_t i = 0; i < bodyImages.size(); ++i)
                {
                    const auto* image = b.BodyTextures[i] ? b.BodyTextures[i] : res->DummyWhiteTexture.get();
                    bodyImages[i] = vk::DescriptorImageInfo{image->GetSampler(), image->GetImageView(),
                                                            vk::ImageLayout::eShaderReadOnlyOptimal};
                }
                writer.WriteCombinedImageSamplers(set, 18, bodyImages);
            }
            if (has(19)) writer.WriteStorageBuffer(set, 19, b.Lighting->GetBuffer());
            if (has(20)) writer.WriteStorageBuffer(set, 20, b.Lights->GetBuffer());
            writer.Update();
        }

        class TraceStage final : public IRenderStage
        {
        public:
            explicit TraceStage(RenderResources& res) : m_Res(res)
            {
            }

            void Initialize()
            {
                m_ParamsBuffer = std::make_unique<VulkanBuffer>(
                    m_Res.Device, MakeUniformBufferSpecification(sizeof(RaytraceParamsGpu)), m_Res.Logger);
                const auto storage = [&](const std::size_t bytes)
                {
                    return std::make_unique<VulkanBuffer>(m_Res.Device, MakeStorageBufferSpecification(bytes, true), m_Res.Logger);
                };
                m_TrailSegments = storage(kMaxTracedTrailSegments * sizeof(TracedTrailSegment));
                m_TrailCells = storage(kMaxTrailCells * sizeof(TrailCell));
                m_TrailIndices = storage(kMaxTrailGridEntries * sizeof(std::uint32_t));
                m_TrailCoarse = storage(kTrailCoarseWords * sizeof(std::uint32_t));
                m_BodyBuffer = storage(kMaxSpheres * sizeof(BodyGpu));
                m_LightingBuffer = storage(kMaxSpheres * sizeof(BodyLightingGpu));
                const std::array<BodyLightingGpu, kMaxSpheres> unlit{};
                m_LightingBuffer->Upload(unlit.data(), sizeof(unlit));
                m_LightBuffer = storage(sizeof(BodyLightBlockGpu));

                const vk::Extent3D probeExtent{kProbeWidth, kProbeHeight * kMaxSpheres, 1};
                m_ProbeImage = std::make_unique<VulkanImage>(
                    m_Res.Device,
                    VulkanImageSpecification{.extent = probeExtent, .format = vk::Format::eR32G32B32A32Sfloat,
                                             .usage = vk::ImageUsageFlagBits::eStorage,
                                             .aspectMask = vk::ImageAspectFlagBits::eColor, .debugName = "BodyProbes"},
                    m_Res.Logger);
                ImmediateSubmit(*m_Res.UploadPool, m_Res.Device->GetBackgroundQueue(), [this](const vk::CommandBuffer cmd)
                {
                    TransitionImageLayout(cmd, m_ProbeImage->GetImage(), vk::Format::eR32G32B32A32Sfloat,
                                          vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
                });
            }

            [[nodiscard]] std::string_view Name() const override { return "Trace"; }

            [[nodiscard]] bool Ready() const override
            {
                {
                    std::scoped_lock lock(m_VariantMutex);
                    if (!m_HaveDemand || !VariantsCompiled(m_Demand)) return false;
                }
                return (!m_Res.Textures || m_Res.Textures->PendingCount() == 0) && m_ProbeFramesSettled
                       && (!m_Res.Mesh || m_Res.Mesh->BlasSettled());
            }

            [[nodiscard]] std::optional<std::string> Failure() const override
            {
                std::scoped_lock lock(m_VariantMutex);
                return CompileFailure(Name(), {&m_Pipeline, &m_FlatPipeline, &m_PipelineF64, &m_MeshPipeline, &m_MeshPipelineF64,
                                               &m_ProbePipeline, &m_ProbePipelineF64, &m_ReducePipeline});
            }

            void Record(RenderFrameContext& ctx) override
            {
                TraceDemand demand{.F64Supported = m_Res.Device->SupportsShaderFloat64(),
                                   .MeshTraceSupported = MeshTraceSupported(m_Res.Device->GetCapabilities()),
                                   .SceneHasMeshes = SceneHasMeshes(ctx.Scene)};
                if (demand.MeshTraceSupported && demand.SceneHasMeshes && WantsTracedMeshes(ctx.Settings))
                {
                    if (VariantsCompiled(RequiredTraceVariants(ctx.Settings, demand)))
                    {
                        auto frame = m_Res.Mesh->Prepare(ctx.Graph, ctx.Scene, ctx.Frame, ctx.Settings, true, *m_Res.DummyWhiteTexture);
                        HashMeshFrame(m_Res.Signature, frame);
                        if (frame.HasTlas)
                        {
                            m_Res.MeshTrace.Active = true;
                            m_Res.MeshTrace.Scene = std::move(frame);
                        }
                    }
                }
                UploadParams(ctx);

                demand.ProbesWanted = m_ProbesActive && m_NumSpheres > 0;
                const auto wanted = RequiredTraceVariants(ctx.Settings, demand);
                // Settings that change for a moment (an export starting or ending) must not start compiles that are not needed
                const auto now = std::chrono::steady_clock::now();
                if (!(wanted == m_RequestedDemand))
                {
                    m_RequestedDemand = wanted;
                    m_RequestedSince = now;
                }
                if (now - m_RequestedSince >= kVariantSettleTime) Ensure(wanted);
                {
                    std::scoped_lock lock(m_VariantMutex);
                    m_Demand = wanted;
                    m_HaveDemand = true;
                }

                const auto kernel = SelectTraceKernel(ctx.Settings, demand.F64Supported, m_Res.MeshTrace.Active);
                const auto [raytracePipeline, f64Used] = ChooseTracePipeline(kernel);
                const std::uint32_t groupsX = ctx.GroupsX;
                const TraceBindings bindings = MakeBindings();

                RecordProbes(ctx, f64Used, bindings);

                ctx.Graph.AddBudgetedComputePass(
                    "Trace", {}, {}, ctx.GroupsX * ctx.GroupsY,
                    [groupsX, raytracePipeline, bindings, set = vk::DescriptorSet{}](
                        const vk::CommandBuffer cmd, RenderGraph& g, const RenderGraphWorkSlice& slice) mutable
                    {
                        const auto pipeline = raytracePipeline ? raytracePipeline->GetPipeline() : nullptr;
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        if (!set)
                        {
                            set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                            WriteTraceSet(bindings, *raytracePipeline, set, bindings.Res->RaytraceImage->GetImageView());
                        }
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        const std::array<std::uint32_t, 2> push{slice.First, groupsX};
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0,
                                          sizeof(push), push.data());
                        cmd.dispatch(slice.Count, 1, 1);
                    }, TraceCostKey(ctx, static_cast<int>(kernel)));
            }

            [[nodiscard]] bool Settled() const noexcept { return m_ProbeFramesSettled; }

            void ApplyJitter(const glm::vec2 jitter)
            {
                m_ParamsBuffer->Upload(&jitter, sizeof(jitter), offsetof(RaytraceParamsGpu, JitterX));
            }

        private:
            void UploadParams(const RenderFrameContext& ctx)
            {
                const auto& camera = ctx.ViewCamera;
                const auto& render = ctx.Settings;

                RaytraceParamsGpu params{};
                params.CameraPos = ctx.Frame.ToRender(camera.GetPosition());
                params.CameraFront = camera.GetFront();
                params.CameraUp = camera.GetUp();
                params.CameraRight = camera.GetRight();
                params.Fov = camera.GetFov();
                params.Aspect = static_cast<float>(ctx.TraceExtent.width) / static_cast<float>(ctx.TraceExtent.height);
                params.ViewProjection = camera.GetViewProjectionMatrix(ctx.Frame);
                FillSceneData(params, ctx.Scene, ctx.Frame);
                UploadBodies(ctx, params);

                params.DebugMode = static_cast<std::int32_t>(render.Debug);
                params.SkyMode = static_cast<std::int32_t>(render.Sky);
                params.MetricType = static_cast<std::int32_t>(render.Solution);
                params.SpacetimeOptions = glm::vec4(render.NedPhotons ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
                params.DiskAccretionRate = render.DiskAccretionRate;
                params.DiskOpacity = render.DiskOpacity;
                params.DiskDisplayTemperature = render.DiskDisplayTemperature;
                params.DiskHotSpots = render.DiskHotSpots;
                FillMetricData(params, m_MetricCache);
                FillDiskPhases(params, ctx.Scene.Clock().Time, render.AccDiskSpeed);
                if (!FillObserverFromBody(params, ctx.Scene, ctx.Inputs.ObserverGuid))
                {
                    FillObserverData(params, static_cast<ObserverKind>(render.Observer),
                                     static_cast<OrbitDirection>(render.ObserverOrbit));
                }
                FillOrbitOverlayData(params, render.ShowCharacteristicRadii && render.TransportMode == Transport::Integrated);
                params.IsPhysicallyAccurate = render.TransportMode == Transport::Integrated ? 1 : 0;
                params.GravitationalLensingEnabled = render.Lensing() ? 1 : 0;
                params.GravitationalRedshiftEnabled = render.GravitationalRedshift ? 1 : 0;
                params.AccretionDiskEnabled = render.AccretionDisk ? 1 : 0;
                params.AccretionDiskVolumetric = render.AccretionDiskVolumetric ? 1 : 0;
                params.RenderBlackHoles = render.RenderBlackHoles ? 1 : 0;
                params.RenderSpheres = render.RenderSpheres ? 1 : 0;
                params.DopplerBeamingEnabled = render.DopplerBeaming ? 1.0f : 0.0f;
                params.AccDiskHeight = render.AccDiskHeight;
                params.AccDiskSpeed = render.AccDiskSpeed;
                params.AccDiskNoiseScale = render.AccDiskNoiseScale;
                params.AccDiskNoiseLOD = render.AccDiskNoiseLOD;
                params.RayStepSize = render.RayStepSize;
                params.MaxRaySteps = render.MaxRaySteps;
                params.AdaptiveStepRate = render.AdaptiveStepRate;
                params.EnableThirdPerson = render.ThirdPerson ? 1 : 0;
                params.ThirdPersonDistance = render.ThirdPersonDistance;
                params.ThirdPersonHeight = render.ThirdPersonHeight;
                if (m_Res.MeshTrace.Active)
                {
                    params.MeshBounds = m_Res.MeshTrace.Scene.Bounds;
                    params.NumMeshInstances = m_Res.MeshTrace.Scene.InstanceCount;
                    const auto& clusters = m_Res.MeshTrace.Scene.Clusters;
                    params.NumMeshClusters = static_cast<std::int32_t>(clusters.size());
                    std::ranges::copy(clusters, params.MeshClusters.begin());
                }

                // Lensed trails prepared by OverlayGeometryStage
                const auto& trails = m_Res.Trails;
                if (m_Res.TrailsActive && params.IsPhysicallyAccurate == 1)
                {
                    UploadTrails(trails);
                    params.TrailGrid = glm::vec4(trails.Radius, static_cast<float>(kTrailGridCells), 1.0f, m_Res.TrailAngularHalfWidth);
                    params.TrailGrid2 = glm::vec4(static_cast<float>(trails.Cells.size()), 0.0f, 0.0f, 0.0f);
                    m_Res.Signature.Value(m_Res.TrailsHash);
                }

                {
                    // After the spheres and traced meshes are filled in: the mouths' object flags read them
                    const auto mouths = CollectMouths(ctx.Scene);
                    FillWormholeData(params, mouths, ctx.Frame);
                    EnsureSecondSky(WormholeSecondSky(mouths));
                }
                m_Res.Signature.Value(params);
                m_ParamsBuffer->Upload(&params, sizeof(params));
            }

            void UploadTrails(const TracedTrails& trails)
            {
                if (m_TrailsUploaded == m_Res.TrailsRevision) return;
                GPP_ZONE("Trails.Upload");
                const auto upload = [](VulkanBuffer& buffer, std::vector<std::byte>& mirror, const void* data, const std::size_t size)
                {
                    if (size == 0) return;
                    const std::span<const std::byte> next(static_cast<const std::byte*>(data), size);
                    for (const auto [offset, length] : ChangedChunks(mirror, next, kTrailUploadChunk))
                        buffer.Upload(next.data() + offset, length, offset);
                    mirror.assign(next.begin(), next.end());
                };
                upload(*m_TrailSegments, m_TrailMirror[0], trails.Segments.data(), trails.Segments.size() * sizeof(TracedTrailSegment));
                upload(*m_TrailCells, m_TrailMirror[1], trails.Cells.data(), trails.Cells.size() * sizeof(TrailCell));
                upload(*m_TrailCoarse, m_TrailMirror[2], trails.Coarse.data(), trails.Coarse.size() * sizeof(std::uint32_t));
                upload(*m_TrailIndices, m_TrailMirror[3], trails.CellSegments.data(), trails.CellSegments.size() * sizeof(std::uint32_t));
                m_TrailsUploaded = m_Res.TrailsRevision;
            }

            // Loads the wormhole scene's second sky when it changes (synchronously: a one-off stall, like the default sky)
            void EnsureSecondSky(const std::string& path)
            {
                if (path == m_Res.SkyboxSecondPath) return;
                m_Res.SkyboxSecondPath = path;
                m_Res.SkyboxSecondRetired = std::move(m_Res.SkyboxSecond);
                if (path.empty()) return;
                m_Res.SkyboxSecond = LoadSkyboxTexture(m_Res.Device, *m_Res.UploadPool, m_Res.Device->GetBackgroundQueue(),
                                                       m_Res.FileSystem, path, m_Res.Logger);
            }

            [[nodiscard]] TraceBindings MakeBindings()
            {
                const auto& traced = m_Res.MeshTrace;
                return TraceBindings{
                    .Res = &m_Res, .Params = m_ParamsBuffer.get(),
                    .Trails = {m_TrailSegments.get(), m_TrailCells.get(), m_TrailIndices.get(), m_TrailCoarse.get()},
                    .Bodies = m_BodyBuffer.get(), .Lighting = m_LightingBuffer.get(), .Lights = m_LightBuffer.get(),
                    .BodyTextures = m_BodySlots.Images(),
                    .Meshes = {.Active = traced.Active, .Tlas = traced.Scene.Tlas, .Instances = traced.Scene.Instances,
                               .Materials = traced.Scene.Materials, .Lights = traced.Scene.Lights,
                               .LightParams = traced.Scene.LightParams, .Dfg = traced.Scene.Dfg,
                               .Textures = traced.Scene.Textures}};
            }

            // Each body traces the sky at its centre into a band of the probe image, then one workgroup per body
            // reduces it into m_LightingBuffer for the camera trace that follows (and the next frame's probes).
            void RecordProbes(RenderFrameContext& ctx, const bool f64, const TraceBindings& bindings)
            {
                const bool wanted = m_ProbesActive && m_NumSpheres > 0;
                // Exports wait until the probes have run twice: the second pass sees bodies lit by the first
                m_ProbeFramesSettled = !wanted || m_ProbeFrames >= 2;
                if (!wanted)
                {
                    m_ProbeFrames = 0;
                    return;
                }
                std::shared_ptr<ShaderPipeline> probe;
                std::shared_ptr<ShaderPipeline> reduceCompiled;
                {
                    std::scoped_lock lock(m_VariantMutex);
                    probe = f64 && Compiled(m_ProbePipelineF64) ? m_ProbePipelineF64 : m_ProbePipeline;
                    reduceCompiled = m_ReducePipeline;
                }
                if (!Compiled(probe) || !Compiled(reduceCompiled)) return;
                ++m_ProbeFrames;
                const auto count = static_cast<std::uint32_t>(m_NumSpheres);
                auto* probeImage = m_ProbeImage.get();
                // Budgeted like the camera trace, so the probes are submitted in slices that each stay well under the
                // driver's GPU timeout (rays starting deep in a near-extremal throat are expensive)
                constexpr std::uint32_t kGroupsPerRow = kProbeWidth / 16;
                const std::uint32_t groups = kGroupsPerRow * (count * kProbeHeight / 16);
                ctx.Graph.AddBudgetedComputePass(
                    "BodyProbes", {}, {}, groups,
                    [probe, bindings, probeImage, set = vk::DescriptorSet{}](
                        const vk::CommandBuffer cmd, RenderGraph& g, const RenderGraphWorkSlice& slice) mutable
                    {
                        const auto pipeline = probe->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        if (!set)
                        {
                            set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                            WriteTraceSet(bindings, *probe, set, probeImage->GetImageView());
                        }
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        const std::array<std::uint32_t, 2> push{slice.First, kGroupsPerRow};
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), push.data());
                        cmd.dispatch(slice.Count, 1, 1);
                    }, ProbeCostKey(ctx, f64));
                auto reduce = reduceCompiled;
                auto* lighting = m_LightingBuffer.get();
                const auto device = m_Res.Device;
                ctx.Graph.AddComputePass(
                    "BodyProbeReduce", {}, {},
                    [reduce, device, probeImage, lighting, count](const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = reduce->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteStorageImage(set, 0, probeImage->GetImageView())
                            .WriteStorageBuffer(set, 1, lighting->GetBuffer())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        const auto bodies = static_cast<std::int32_t>(count);
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(bodies), &bodies);
                        cmd.dispatch(count, 1, 1);
                    });
            }

            // Surfaces of the spheres FillSceneData uploaded; textures that are still loading are left out for now
            void UploadBodies(const RenderFrameContext& ctx, const RaytraceParamsGpu& params)
            {
                m_NumSpheres = ctx.Settings.RenderSpheres ? params.NumSpheres : 0;
                const bool probe = ctx.Settings.BodyLightingMode == BodyLighting::Probe;
                m_ProbesActive = probe && ctx.Settings.TransportMode != Transport::Straight;
                const auto mode = !probe ? BodyLightingMode::Fixed
                                  : m_ProbesActive ? BodyLightingMode::Probe : BodyLightingMode::LightsOnly;
                auto lights = FillLightData(ctx.Scene, ctx.Frame, mode);
                lights.Header.w = ctx.Settings.BodyAtmospheres ? std::clamp(ctx.Settings.BodyAtmosphereSamples, 1, 64) : 0;
                if (m_NumSpheres > 0 && ctx.Settings.TransportMode != Transport::Straight)
                {
                    const auto local = ChooseLocalFrame(ctx.Scene, ctx.Frame, ctx.ViewCamera.GetPosition());
                    lights.Header.z = local.Sphere;
                    lights.PatchCamera = glm::vec4(local.CameraOffset,
                                                   static_cast<float>(std::clamp(ctx.Settings.TerrainSteps, 8, 512)));
                }
                m_Res.Signature.Value(lights);
                m_LightBuffer->Upload(&lights, sizeof(lights));

                m_BodySlots.Clear();
                auto* textures = m_Res.Textures.get();
                const bool sampled = m_Res.Device->GetCapabilities().DescriptorIndexing && ctx.Settings.BodyTextures;
                const auto bodies = FillBodyData(ctx.Scene, [&](const std::string& path, const TextureRole role)
                {
                    if (!sampled || path.empty() || !textures) return -1;
                    return m_BodySlots.Assign(textures->Get(path, role));
                }, ctx.Frame.LengthUnitM);
                if (m_BodySlots.Overflowed() && !m_WarnedBodySlots)
                {
                    m_Res.Logger->Warn("Bodies use more than {} textures, the rest are drawn untextured", kBodyTextureSlots);
                    m_WarnedBodySlots = true;
                }
                m_Res.Signature.Value(bodies);
                for (const auto* image : m_BodySlots.Images()) m_Res.Signature.Pointer(image);
                m_BodyBuffer->Upload(bodies.data(), sizeof(bodies));
            }

            [[nodiscard]] static bool SceneHasMeshes(const Scene& scene)
            {
                for (const auto [entity, mesh] : scene.Registry().view<const MeshComponent>().each())
                {
                    if (!mesh.AssetPath.empty()) return true;
                }
                return false;
            }

            [[nodiscard]] bool VariantsCompiled(const TraceVariants& v) const
            {
                const auto ok = [](const bool wanted, const std::shared_ptr<ShaderPipeline>& pipeline)
                {
                    return !wanted || Compiled(pipeline);
                };
                return ok(v.Flat, m_FlatPipeline) && ok(v.Marcher, m_Pipeline) && ok(v.MarcherF64, m_PipelineF64)
                       && ok(v.Mesh, m_MeshPipeline) && ok(v.MeshF64, m_MeshPipelineF64) && ok(v.Probe, m_ProbePipeline)
                       && ok(v.ProbeF64, m_ProbePipelineF64) && ok(v.Reduce, m_ReducePipeline);
            }

            // Starts compiling whichever of the wanted variants does not exist yet; compilation runs on the thread pool
            void Ensure(const TraceVariants& wanted)
            {
                std::scoped_lock lock(m_VariantMutex);
                std::unordered_map<std::string, std::string> defines;
                // Bodies sample their maps with non-uniform indices; without descriptor indexing they stay untextured
                if (m_Res.Device->GetCapabilities().DescriptorIndexing) defines["GPP_BODY_TEXTURES"] = "1";
                const auto with = [&defines](std::initializer_list<std::pair<const std::string, std::string>> extra)
                {
                    auto all = defines;
                    all.insert(extra);
                    return all;
                };
                const auto make = [this](std::shared_ptr<ShaderPipeline>& slot, const bool wantedVariant, const char* file,
                                         std::unordered_map<std::string, std::string> variantDefines)
                {
                    if (wantedVariant && !slot) slot = MakeComputePipeline(m_Res, file, std::move(variantDefines));
                };
                const auto meshDefines = [&](const bool f64)
                {
                    auto all = MeshShaderDefines(m_Res.Device->GetCapabilities(),
                                                 GltfTextureCapacity(m_Res.Device->GetCapabilities()), false);
                    all.emplace("GPP_MESH_TRACE", "1");
                    for (const auto& [name, value] : defines) all.emplace(name, value);
                    if (f64) all.emplace("GPP_PRECISION_F64", "1");
                    return all;
                };
                make(m_Pipeline, wanted.Marcher, "black_hole_rendering.comp", defines);
                make(m_FlatPipeline, wanted.Flat, "flat_rendering.comp", defines);
                make(m_PipelineF64, wanted.MarcherF64, "black_hole_rendering.comp", with({{"GPP_PRECISION_F64", "1"}}));
                make(m_ProbePipeline, wanted.Probe, "black_hole_rendering.comp", with({{"GPP_BODY_PROBE", "1"}}));
                make(m_ProbePipelineF64, wanted.ProbeF64, "black_hole_rendering.comp",
                     with({{"GPP_BODY_PROBE", "1"}, {"GPP_PRECISION_F64", "1"}}));
                make(m_ReducePipeline, wanted.Reduce, "body_probe_reduce.comp", {});
                make(m_MeshPipeline, wanted.Mesh, "black_hole_rendering.comp", meshDefines(false));
                make(m_MeshPipelineF64, wanted.MeshF64, "black_hole_rendering.comp", meshDefines(true));
            }

            // The pipeline for the kernel if it is compiled, else the closest compiled one so the viewport keeps drawing
            [[nodiscard]] std::pair<std::shared_ptr<ShaderPipeline>, bool> ChooseTracePipeline(const TraceKernel kernel) const
            {
                std::scoped_lock lock(m_VariantMutex);
                struct Candidate
                {
                    const std::shared_ptr<ShaderPipeline>* Pipeline;
                    bool F64;
                };
                std::vector<Candidate> order;
                switch (kernel)
                {
                case TraceKernel::Flat: order = {{&m_FlatPipeline, false}}; break;
                case TraceKernel::MarcherMeshesF64:
                    order = {{&m_MeshPipelineF64, true}, {&m_MeshPipeline, false}, {&m_PipelineF64, true}, {&m_Pipeline, false}};
                    break;
                case TraceKernel::MarcherMeshes: order = {{&m_MeshPipeline, false}, {&m_Pipeline, false}}; break;
                case TraceKernel::MarcherF64: order = {{&m_PipelineF64, true}, {&m_Pipeline, false}}; break;
                case TraceKernel::Marcher: order = {{&m_Pipeline, false}}; break;
                }
                for (const auto& candidate : order)
                {
                    if (Compiled(*candidate.Pipeline)) return {*candidate.Pipeline, candidate.F64};
                }
                return {*order.front().Pipeline, order.front().F64};
            }

            RenderResources& m_Res;
            mutable std::mutex m_VariantMutex;
            TraceVariants m_Demand;
            bool m_HaveDemand = false;
            TraceVariants m_RequestedDemand;
            std::chrono::steady_clock::time_point m_RequestedSince = std::chrono::steady_clock::now();
            static constexpr std::chrono::milliseconds kVariantSettleTime{200};
            std::shared_ptr<ShaderPipeline> m_Pipeline;
            std::shared_ptr<ShaderPipeline> m_PipelineF64;
            std::shared_ptr<ShaderPipeline> m_FlatPipeline;
            std::shared_ptr<ShaderPipeline> m_MeshPipeline;
            std::shared_ptr<ShaderPipeline> m_MeshPipelineF64;
            std::unique_ptr<VulkanBuffer> m_ParamsBuffer;
            MetricCache m_MetricCache;
            static constexpr std::size_t kTrailUploadChunk = 4096;
            std::array<std::vector<std::byte>, 4> m_TrailMirror;
            std::uint64_t m_TrailsUploaded{std::numeric_limits<std::uint64_t>::max()};
            std::unique_ptr<VulkanBuffer> m_TrailSegments;
            std::unique_ptr<VulkanBuffer> m_TrailCells;
            std::unique_ptr<VulkanBuffer> m_TrailIndices;
            std::unique_ptr<VulkanBuffer> m_TrailCoarse;
            std::unique_ptr<VulkanBuffer> m_BodyBuffer;
            std::unique_ptr<VulkanBuffer> m_LightingBuffer;
            std::unique_ptr<VulkanBuffer> m_LightBuffer;
            std::unique_ptr<VulkanImage> m_ProbeImage;
            std::shared_ptr<ShaderPipeline> m_ProbePipeline;
            std::shared_ptr<ShaderPipeline> m_ProbePipelineF64;
            std::shared_ptr<ShaderPipeline> m_ReducePipeline;
            int m_NumSpheres = 0;
            bool m_ProbesActive = false;
            int m_ProbeFrames = 0;
            bool m_ProbeFramesSettled = true;
            TextureSlotTable<kBodyTextureSlots> m_BodySlots;
            bool m_WarnedBodySlots = false;
        };

        class AccumulateStage final : public IRenderStage
        {
        public:
            explicit AccumulateStage(RenderResources& res) : m_Res(res)
            {
                m_Pipeline = MakeComputePipeline(res, "accumulate.comp");
            }

            [[nodiscard]] std::string_view Name() const override { return "Accumulate"; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override { return settings.Accumulate; }
            [[nodiscard]] bool Ready() const override { return Compiled(m_Pipeline); }
            [[nodiscard]] std::optional<std::string> Failure() const override { return CompileFailure(Name(), {&m_Pipeline}); }

            void Record(RenderFrameContext& ctx) override
            {
                const auto device = m_Res.Device;
                auto* res = &m_Res;
                const auto accumulate = m_Pipeline;
                const auto groupsX = ctx.GroupsX;
                const auto groupsY = ctx.GroupsY;
                ctx.Graph.AddComputePass(
                    "Accumulate", {}, {},
                    [device, res, accumulate, groupsX, groupsY](const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = accumulate->GetPipeline();
                        if (!pipeline || !res->Plan.Accumulate || !res->HistoryImage) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteStorageImage(set, 0, res->RaytraceImage->GetImageView())
                            .WriteStorageImage(set, 1, res->HistoryImage->GetImageView())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        const float weight = res->Plan.Weight;
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(weight), &weight);
                        cmd.dispatch(groupsX, groupsY, 1);
                    });
            }

        private:
            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
        };

        // Meters the traced image and writes the tone mapper's exposure to a 1x1 image (always 1 without tone mapping)
        class ExposureStage final : public IRenderStage
        {
        public:
            ExposureStage(RenderResources& res, const std::chrono::steady_clock::time_point& start) : m_Res(res), m_StartTime(start)
            {
                m_Pipeline = MakeComputePipeline(res, "exposure.comp");
            }

            [[nodiscard]] std::string_view Name() const override { return "Exposure"; }
            [[nodiscard]] bool Ready() const override { return Compiled(m_Pipeline); }
            [[nodiscard]] std::optional<std::string> Failure() const override { return CompileFailure(Name(), {&m_Pipeline}); }

            void Record(RenderFrameContext& ctx) override
            {
                const auto device = m_Res.Device;
                auto* res = &m_Res;
                const auto exposure = m_Pipeline;
                const bool physical = ctx.Settings.Exposure == ExposureMode::Physical;
                // Image value 1 is the 203 cd/m^2 reference white: the photometric exposure scale acts on cd/m^2
                const float physicalScale = physical
                    ? static_cast<float>(Radiometry::ExposureScale(Radiometry::PhysicalCamera{
                          ctx.Settings.CameraAperture, ctx.Settings.CameraShutter, ctx.Settings.CameraIso})
                                         * Radiometry::kHdrReferenceWhite)
                    : 0.0f;
                const bool metering = ctx.Settings.ToneMapping != ToneMap::None && ctx.Settings.Exposure == ExposureMode::Auto;
                ExposureStep step;
                if (metering)
                {
                    const bool interactive = ctx.Inputs.Interactive;
                    const double time = interactive
                        ? std::chrono::duration<double>(std::chrono::steady_clock::now() - m_StartTime).count()
                        : ctx.Scene.Clock().Elapsed;
                    if (m_Res.ExposureImage.get() != m_Image)
                    {
                        m_Image = m_Res.ExposureImage.get();
                        m_Adaptation.Reset();
                    }
                    const auto context = ctx.Inputs.SceneId * 2 + (interactive ? 1u : 0u);
                    step = m_Adaptation.Next(time, ctx.Settings.AutoExposureAdaptation, context);
                }
                else m_Adaptation.Reset();
                struct { std::int32_t Enabled; std::int32_t Auto; float Ev; float Key; float PhysicalScale; float Alpha; std::int32_t Commit; } push{
                    ctx.Settings.ToneMapping != ToneMap::None ? 1 : 0,
                    ctx.Settings.Exposure == ExposureMode::Auto ? 1 : 0,
                    ctx.Settings.ExposureEv, ctx.Settings.AutoExposureKey, physicalScale, step.Alpha, step.Commit ? 1 : 0};
                ctx.Graph.AddComputePass(
                    "Exposure", {}, {},
                    [device, res, exposure, push](const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = exposure->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteStorageImage(set, 0, res->RaytraceImage->GetImageView())
                            .WriteStorageImage(set, 1, res->ExposureImage->GetImageView())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
                        cmd.dispatch(1, 1, 1);
                    });
            }

        private:
            RenderResources& m_Res;
            std::chrono::steady_clock::time_point m_StartTime;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
            ExposureAdaptation m_Adaptation;
            const void* m_Image = nullptr;
        };

        class BloomStage final : public IRenderStage
        {
        public:
            explicit BloomStage(RenderResources& res) : m_Res(res)
            {
                m_ExtractPipeline = MakeComputePipeline(res, "bloom_extract.comp");
                m_BlurPipeline = MakeComputePipeline(res, "bloom_blur.comp");
            }

            [[nodiscard]] std::string_view Name() const override { return "Bloom"; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override { return settings.UsesBloomChain(); }
            [[nodiscard]] bool Ready() const override { return Compiled(m_ExtractPipeline) && Compiled(m_BlurPipeline); }
            [[nodiscard]] std::optional<std::string> Failure() const override
            {
                return CompileFailure(Name(), {&m_ExtractPipeline, &m_BlurPipeline});
            }

            void Record(RenderFrameContext& ctx) override
            {
                const auto device = m_Res.Device;
                const auto groupsX = ctx.GroupsX;
                const auto groupsY = ctx.GroupsY;
                auto* res = &m_Res;
                const auto extract = m_ExtractPipeline;
                const auto blur = m_BlurPipeline;

                ctx.Graph.AddComputePass(
                    "BloomExtract", {}, {},
                    [device, groupsX, groupsY, res, extract, threshold = ctx.Settings.BloomThreshold](
                        const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = extract->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteStorageImage(set, 0, res->RaytraceImage->GetImageView())
                            .WriteStorageImage(set, 1, res->BloomBrightImage->GetImageView())
                            .WriteStorageImage(set, 2, res->ExposureImage->GetImageView())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(float), &threshold);
                        cmd.dispatch(groupsX, groupsY, 1);
                    });

                // The blur kernel is fixed in tracer pixels; a Gaussian's width grows with the square root of the
                // pass count, so passes follow the square of the scale to keep the glow the same size on screen
                const float scale = std::clamp(ctx.Settings.ResolutionScale, 25.0f, 200.0f) / 100.0f;
                const int passes = std::clamp(static_cast<int>(std::lround(static_cast<float>(ctx.Settings.BloomBlurPasses) * scale * scale)), 1, 20);
                int finalBlurIndex = 0;
                VulkanImage* src = m_Res.BloomBrightImage.get();
                for (int i = 0; i < passes * 2; ++i)
                {
                    const int horizontal = (i % 2 == 0) ? 1 : 0;
                    const int dstIndex = horizontal ? 0 : 1;
                    VulkanImage* dst = m_Res.BloomBlurImages[static_cast<std::size_t>(dstIndex)].get();
                    ctx.Graph.AddComputePass(
                        "BloomBlur", {}, {},
                        [device, groupsX, groupsY, src, dst, horizontal, blur](const vk::CommandBuffer cmd, RenderGraph& g)
                        {
                            const auto pipeline = blur->GetPipeline();
                            if (!pipeline) return;
                            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                            const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                            DescriptorSetWriter(device->GetDevice())
                                .WriteStorageImage(set, 0, src->GetImageView())
                                .WriteStorageImage(set, 1, dst->GetImageView())
                                .Update();
                            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                            cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(int), &horizontal);
                            cmd.dispatch(groupsX, groupsY, 1);
                        });
                    src = dst;
                    finalBlurIndex = dstIndex;
                }
                m_Res.BloomResult = m_Res.BloomBlurImages[static_cast<std::size_t>(finalBlurIndex)].get();
            }

        private:
            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_ExtractPipeline;
            std::shared_ptr<ShaderPipeline> m_BlurPipeline;
        };

        class LensFlareStage final : public IRenderStage
        {
        public:
            explicit LensFlareStage(RenderResources& res) : m_Res(res)
            {
                m_Pipeline = MakeComputePipeline(res, "lens_flare.comp");
            }

            [[nodiscard]] std::string_view Name() const override { return "LensFlare"; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override { return settings.LensFlare; }
            [[nodiscard]] bool Ready() const override { return Compiled(m_Pipeline); }
            [[nodiscard]] std::optional<std::string> Failure() const override { return CompileFailure(Name(), {&m_Pipeline}); }

            void Record(RenderFrameContext& ctx) override
            {
                const auto device = m_Res.Device;
                auto* res = &m_Res;
                const auto flare = m_Pipeline;
                const auto groupsX = ctx.GroupsX;
                const auto groupsY = ctx.GroupsY;
                VulkanImage* blurred = m_Res.BloomResult;
                ctx.Graph.AddComputePass(
                    "LensFlare", {}, {},
                    [device, groupsX, groupsY, res, flare, blurred, settings = ctx.Settings](
                        const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = flare->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteStorageImage(set, 0, blurred->GetImageView())
                            .WriteStorageImage(set, 1, res->LensFlareImage->GetImageView())
                            .WriteStorageImage(set, 2, res->ExposureImage->GetImageView())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline->GetLayout(), 0, set, {});
                        struct { float Intensity; float Threshold; std::int32_t Enabled; } push{
                            settings.LensFlareIntensity, settings.LensFlareThreshold, settings.LensFlare ? 1 : 0
                        };
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
                        cmd.dispatch(groupsX, groupsY, 1);
                    });
            }

        private:
            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
        };

        class CompositeStage final : public IRenderStage
        {
        public:
            explicit CompositeStage(RenderResources& res) : m_Res(res) {}

            [[nodiscard]] std::string_view Name() const override { return "Composite"; }
            [[nodiscard]] bool Ready() const override { return Compiled(m_Pipeline); }
            [[nodiscard]] std::optional<std::string> Failure() const override { return CompileFailure(Name(), {&m_Pipeline}); }

            void Record(RenderFrameContext& ctx) override
            {
                if (!m_Pipeline || m_ColorFormat != ctx.ColorFormat || m_DepthFormat != ctx.DepthFormat)
                {
                    m_Pipeline = MakeRasterPipeline(m_Res, ctx.ColorFormat, ctx.DepthFormat, false,
                                                    vk::PrimitiveTopology::eTriangleList, "blackhole_display.vert",
                                                    "blackhole_display.frag", "composite display");
                    m_ColorFormat = ctx.ColorFormat;
                    m_DepthFormat = ctx.DepthFormat;
                }
                if (!m_Pipeline) return;

                std::optional<RenderGraphAttachment> depthAttachment;
                if (ctx.DepthTarget != kInvalidRenderGraphHandle)
                {
                    depthAttachment = RenderGraphAttachment{
                        .Handle = ctx.DepthTarget, .LoadOp = vk::AttachmentLoadOp::eClear,
                        .Clear = vk::ClearValue(vk::ClearDepthStencilValue(1.0f, 0))
                    };
                }
                const auto device = m_Res.Device;
                auto* res = &m_Res;
                const auto composite = m_Pipeline;
                VulkanImage* bloom = m_Res.BloomResult;
                const auto traceExtent = ctx.TraceExtent;
                ctx.Graph.AddGraphicsPass(
                    "Composite", {}, {},
                    {RenderGraphAttachment{
                        .Handle = ctx.ColorTarget, .LoadOp = vk::AttachmentLoadOp::eClear,
                        .Clear = vk::ClearValue(vk::ClearColorValue(0.0f, 0.0f, 0.0f, 1.0f))
                    }},
                    depthAttachment,
                    [device, res, composite, bloom, traceExtent, settings = ctx.Settings](
                        const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = composite->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteCombinedImageSampler(set, 0, res->RaytraceImage->GetImageView(), res->RaytraceImage->GetSampler(),
                                                       vk::ImageLayout::eGeneral)
                            .WriteCombinedImageSampler(set, 1, bloom->GetImageView(), bloom->GetSampler(),
                                                       vk::ImageLayout::eGeneral)
                            .WriteCombinedImageSampler(set, 2, res->LensFlareImage->GetImageView(), res->LensFlareImage->GetSampler(),
                                                       vk::ImageLayout::eGeneral)
                            .WriteCombinedImageSampler(set, 3, res->ExposureImage->GetImageView(), res->ExposureImage->GetSampler(),
                                                       vk::ImageLayout::eGeneral)
                            .WriteCombinedImageSampler(set, 4, res->BloomBrightImage->GetImageView(),
                                                       res->BloomBrightImage->GetSampler(), vk::ImageLayout::eGeneral)
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline->GetLayout(), 0, set, {});
                        struct
                        {
                            std::int32_t FxaaEnabled;
                            std::int32_t BloomEnabled;
                            float BloomIntensity;
                            std::int32_t BloomDebug;
                            std::int32_t LensFlareEnabled;
                            float LensFlareIntensity;
                            float RtWidth;
                            float RtHeight;
                            std::int32_t ToneMapping;
                            std::int32_t StageView;
                            std::int32_t BloomChain;
                        } push{settings.Fxaa ? 1 : 0, settings.Bloom ? 1 : 0, settings.BloomIntensity,
                               settings.BloomDebug ? 1 : 0, settings.LensFlare ? 1 : 0, settings.LensFlareIntensity,
                               static_cast<float>(traceExtent.width), static_cast<float>(traceExtent.height),
                               static_cast<std::int32_t>(settings.ToneMapping), static_cast<std::int32_t>(settings.Stage),
                               settings.UsesBloomChain() ? 1 : 0};
                        cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
                        cmd.draw(3, 1, 0, 0);
                    });
            }

        private:
            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
            vk::Format m_ColorFormat{vk::Format::eUndefined};
            vk::Format m_DepthFormat{vk::Format::eUndefined};
        };

        class GravityGridStage final : public IRenderStage
        {
        public:
            explicit GravityGridStage(RenderResources& res) : m_Res(res)
            {
                m_ParamsBuffer = std::make_unique<VulkanBuffer>(
                    res.Device, MakeUniformBufferSpecification(sizeof(GravityGridParamsGpu)), res.Logger);
                CreateMesh();
            }

            [[nodiscard]] std::string_view Name() const override { return "GravityGrid"; }
            [[nodiscard]] bool RasterOverlay() const override { return true; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override { return settings.ShowGravityGrid; }

            void Record(RenderFrameContext& ctx) override
            {
                if (!m_Pipeline || m_ColorFormat != ctx.ColorFormat)
                {
                    m_Pipeline = MakeRasterPipeline(m_Res, ctx.ColorFormat, vk::Format::eUndefined, true,
                                                    vk::PrimitiveTopology::eTriangleList, "plane_grid.vert",
                                                    "plane_grid.frag", "gravity grid");
                    m_ColorFormat = ctx.ColorFormat;
                }
                if (!m_Pipeline) return;

                GravityGridParamsGpu params{};
                params.ViewProjection = ctx.ViewCamera.GetViewProjectionMatrix(ctx.Frame)
                                        * glm::translate(glm::mat4(1.0f), ctx.Frame.ToRender(glm::dvec3(0.0)));
                params.PlaneY = kGravityGridPlaneY;
                params.CellSize = kGravityGridCellSize;
                params.LineThickness = kGravityGridLineThickness;
                params.Opacity = kGravityGridOpacity;
                params.Color = glm::vec3(kGravityGridColor.R, kGravityGridColor.G, kGravityGridColor.B);
                FillGravityGridData(params, ctx.Scene, ctx.Frame);
                m_Res.Signature.Value(params);
                m_ParamsBuffer->Upload(&params, sizeof(params));

                const auto device = m_Res.Device;
                const auto grid = m_Pipeline;
                auto* self = this;
                ctx.Graph.AddGraphicsPass(
                    "GravityGrid", {}, {},
                    {RenderGraphAttachment{.Handle = ctx.ColorTarget, .LoadOp = vk::AttachmentLoadOp::eLoad}},
                    std::nullopt,
                    [device, grid, self](const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = grid->GetPipeline();
                        if (!pipeline || self->m_IndexCount == 0) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->GetPipeline());
                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        DescriptorSetWriter(device->GetDevice())
                            .WriteUniformBuffer(set, 0, self->m_ParamsBuffer->GetBuffer())
                            .Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline->GetLayout(), 0, set, {});
                        BindVertexBuffer(cmd, self->m_VertexBuffer->GetBuffer());
                        BindIndexBuffer(cmd, self->m_IndexBuffer->GetBuffer());
                        cmd.drawIndexed(self->m_IndexCount, 1, 0, 0, 0);
                    });
            }

        private:
            void CreateMesh()
            {
                constexpr int N = kGravityGridResolution;
                constexpr int vertsPerSide = N + 1;
                std::vector<glm::vec3> vertices;
                vertices.reserve(static_cast<std::size_t>(vertsPerSide) * vertsPerSide);
                const float half = kGravityGridPlaneSize * 0.5f;
                for (int z = 0; z <= N; ++z)
                {
                    const float wz = -half + (static_cast<float>(z) / N) * kGravityGridPlaneSize;
                    for (int x = 0; x <= N; ++x)
                    {
                        const float wx = -half + (static_cast<float>(x) / N) * kGravityGridPlaneSize;
                        vertices.emplace_back(wx, kGravityGridPlaneY, wz);
                    }
                }

                std::vector<std::uint32_t> indices;
                indices.reserve(static_cast<std::size_t>(N) * N * 6);
                for (int z = 0; z < N; ++z)
                {
                    for (int x = 0; x < N; ++x)
                    {
                        const auto i0 = static_cast<std::uint32_t>(z * vertsPerSide + x);
                        const std::uint32_t i1 = i0 + 1;
                        const std::uint32_t i2 = i0 + vertsPerSide;
                        const std::uint32_t i3 = i2 + 1;
                        indices.insert(indices.end(), {i0, i2, i1, i1, i2, i3});
                    }
                }

                const auto vertexBytes = static_cast<vk::DeviceSize>(vertices.size() * sizeof(glm::vec3));
                m_VertexBuffer = std::make_unique<VulkanBuffer>(
                    m_Res.Device, MakeVertexBufferSpecification(vertexBytes, true), m_Res.Logger);
                m_VertexBuffer->Upload(vertices.data(), vertexBytes);

                const auto indexBytes = static_cast<vk::DeviceSize>(indices.size() * sizeof(std::uint32_t));
                m_IndexBuffer = std::make_unique<VulkanBuffer>(
                    m_Res.Device, MakeIndexBufferSpecification(indexBytes, true), m_Res.Logger);
                m_IndexBuffer->Upload(indices.data(), indexBytes);
                m_IndexCount = static_cast<std::uint32_t>(indices.size());
            }

            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
            vk::Format m_ColorFormat{vk::Format::eUndefined};
            std::unique_ptr<VulkanBuffer> m_ParamsBuffer;
            std::unique_ptr<VulkanBuffer> m_VertexBuffer;
            std::unique_ptr<VulkanBuffer> m_IndexBuffer;
            std::uint32_t m_IndexCount{0};
        };

        class PhysicsDebugStage final : public IRenderStage
        {
        public:
            PhysicsDebugStage(RenderResources& res, DebugLines& lines) : m_Res(res), m_Lines(lines) {}

            [[nodiscard]] std::string_view Name() const override { return "PhysicsDebug"; }
            [[nodiscard]] bool RasterOverlay() const override { return true; }
            // Also runs once when switched off so PhysX stops producing the lines
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override
            {
                return settings.ShowPhysicsDebug || m_WasEnabled;
            }

            void Record(RenderFrameContext& ctx) override
            {
                const bool enabled = ctx.Settings.ShowPhysicsDebug;
                m_WasEnabled = enabled;
                const auto& physics = ctx.Inputs.Physics;
                if (!physics) return;
                physics->SetDebugVisualizationEnabled(enabled);
                if (!enabled) return;

                const auto lines = physics->GetDebugLines();
                if (lines.empty()) return;

                std::vector<float> vertices;
                vertices.reserve(lines.size() * 2 * 6);
                const glm::dvec3 physicsOrigin = physics->Origin();
                const auto toRender = [&](const physx::PxVec3& p)
                {
                    return ctx.Frame.ToRender(physicsOrigin + glm::dvec3(p.x, p.y, p.z));
                };
                const auto append = [&](const glm::vec3& position, const physx::PxU32 argb)
                {
                    const auto color = PhysicsDebugColor(argb);
                    vertices.insert(vertices.end(), {position.x, position.y, position.z, color.R, color.G, color.B});
                };
                for (const auto& line : lines)
                {
                    append(toRender(line.pos0), line.color0);
                    append(toRender(line.pos1), line.color1);
                }

                m_Lines.EnsurePipeline(m_Res, ctx.ColorFormat);
                if (!m_Lines.Pipeline) return;
                m_Res.Signature.Span<float>(vertices);
                m_Lines.Upload(m_Res, m_Buffer, vertices);
                RecordLinePass(ctx, "PhysicsDebug", m_Lines, m_Buffer.get(),
                               static_cast<std::uint32_t>(lines.size()) * 2);
            }

        private:
            RenderResources& m_Res;
            DebugLines& m_Lines;
            std::unique_ptr<VulkanBuffer> m_Buffer;
            bool m_WasEnabled{false};
        };

        // Every rasterised overlay line of the frame (characteristic radii of non-traced holes, tidal glyphs, predicted
        // orbits, object path trails), computed once before the trace. With the Integrated transport the parts inside the first hole's
        // integration sphere go to the tracer instead (res.Trails), which draws them lensed; the rest stays rasterised
        // and is aberrated for a moving camera. Predictions are integrated again only when a body's state or the span
        // changed, so a paused scene costs nothing per frame. See docs/notes/orbit_overlays_and_nodes.md.
        class OverlayGeometryStage final : public IRenderStage
        {
        public:
            OverlayGeometryStage(RenderResources& res, ObjectPathTracker& tracker, std::mutex& mutex)
                : m_Res(res), m_Tracker(tracker), m_Mutex(mutex)
            {
            }

            [[nodiscard]] std::string_view Name() const override { return "OverlayGeometry"; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override
            {
                return settings.ShowObjectPaths || settings.ShowCharacteristicRadii || settings.ShowPredictedOrbits
                       || settings.ShowTidalAxes || settings.ShowBodyOrbits || settings.ShowWormholeEmbedding;
            }
            [[nodiscard]] bool EnabledFor(const RenderFrameContext& ctx) const override
            {
                return Enabled(ctx.Settings) || !ctx.Inputs.ExtraLines.empty();
            }

            void Record(RenderFrameContext& ctx) override
            {
                GPP_ZONE("Overlay.Geometry");
                static const glm::vec3 kMeshColor{0.2f, 0.8f, 0.2f};
                static const glm::vec3 kSphereColor{0.8f, 0.2f, 0.8f};

                const bool integrated = ctx.Settings.TransportMode == Transport::Integrated;
                const auto primary = integrated ? PrimaryHole(ctx.Scene) : std::nullopt;

                m_Radii.clear();
                if (ctx.Settings.ShowCharacteristicRadii)
                {
                    // The integrated tracer draws the first hole's rings itself (orbitRingColor); other holes stay lines
                    m_Radii = CharacteristicRadiiOverlay(ctx.Scene, 96, primary ? primary->first : 0);
                }
                if (ctx.Settings.ShowPredictedOrbits) UpdatePredictions(ctx.Scene, ctx.Settings.PredictionSpan, ctx.Inputs.ObserverGuid);
                m_BodyOrbits.clear();
                if (ctx.Settings.ShowBodyOrbits)
                {
                    const auto& camera = ctx.ViewCamera;
                    m_BodyOrbits = BodyOrbitsOverlay(
                        ctx.Scene,
                        {.Position = camera.GetPosition(), .Front = camera.GetFront(), .Right = camera.GetRight(), .Up = camera.GetUp(),
                         .PixelAngle = 2.0 * std::tan(0.5 * glm::radians(static_cast<double>(camera.GetFov()))) /
                                       static_cast<double>(std::max(ctx.TraceExtent.height, 1u)),
                         .ViewHalfAngle = std::atan(std::tan(0.5 * glm::radians(static_cast<double>(camera.GetFov()))) *
                                                    std::hypot(1.0, static_cast<double>(ctx.TraceExtent.width) /
                                                                        static_cast<double>(std::max(ctx.TraceExtent.height, 1u)))),
                         .ViewHeightPixels = static_cast<double>(ctx.TraceExtent.height)});
                }
                if (ctx.Settings.ShowTidalAxes)
                {
                    // Glyphs sit at the bodies, so like the radii they stay rasterised and unlensed
                    const auto glyphs = TidalAxesOverlay(ctx.Scene, ctx.Settings.TidalAxesScale, ctx.Inputs.ObserverGuid);
                    m_Radii.insert(m_Radii.end(), glyphs.begin(), glyphs.end());
                }
                if (ctx.Settings.ShowWormholeEmbedding)
                {
                    const auto embedding = WormholeEmbeddingOverlay(ctx.Scene);
                    m_Radii.insert(m_Radii.end(), embedding.begin(), embedding.end());
                }
                // The ray inspector's path is a world curve like the radii: rasterised, unlensed
                m_Radii.insert(m_Radii.end(), ctx.Inputs.ExtraLines.begin(), ctx.Inputs.ExtraLines.end());
                std::vector<OverlaySegment> trails;
                if (ctx.Settings.ShowPredictedOrbits)
                {
                    UpdatePredictions(ctx.Scene, ctx.Settings.PredictionSpan, ctx.Inputs.ObserverGuid);
                    trails = m_Predictions;
                }
                if (ctx.Settings.ShowObjectPaths)
                {
                    std::scoped_lock lock(m_Mutex);
                    const auto append = [&](const auto& histories, const glm::vec3& color)
                    {
                        for (const auto& [guid, history] : histories)
                        {
                            for (std::size_t i = 1; i < history.size(); ++i) trails.push_back({history[i - 1], history[i], color});
                        }
                    };
                    append(m_Tracker.MeshHistories(), kMeshColor);
                    append(m_Tracker.SphereHistories(), kSphereColor);
                }

                std::vector<RenderSegment> render;
                render.reserve(m_Radii.size() + trails.size());
                for (const auto& segment : m_Radii) render.push_back({ctx.Frame.ToRender(segment.A), ctx.Frame.ToRender(segment.B), segment.Color});
                std::vector<RenderSegment> raster = render;
                render.clear();
                for (const auto& segment : trails) render.push_back({ctx.Frame.ToRender(segment.A), ctx.Frame.ToRender(segment.B), segment.Color});
                if (primary)
                {
                    // Object paths record a point per tick; 1 % of M is far below anything visible
                    const auto& hole = ctx.Scene.Registry().get<const BlackHoleComponent>(ctx.Scene.FindByGuid(primary->first));
                    render = SimplifyTrails(render, 0.01f * ctx.Frame.GeometricMass(hole.Mass));
                }

                std::uint64_t pathRevision = 0;
                if (ctx.Settings.ShowObjectPaths)
                {
                    std::scoped_lock lock(m_Mutex);
                    pathRevision = m_Tracker.Revision();
                }
                const BlackHoleComponent* hole =
                    primary ? &ctx.Scene.Registry().get<const BlackHoleComponent>(ctx.Scene.FindByGuid(primary->first)) : nullptr;
                SignatureHasher key;
                key.Value(ctx.Settings.ShowCharacteristicRadii);
                key.Value(ctx.Settings.ShowPredictedOrbits);
                key.Value(ctx.Settings.ShowObjectPaths);
                key.Value(ctx.Settings.ShowBodyOrbits);
                key.Value(ctx.Frame.OriginM);
                key.Value(ctx.Frame.LengthUnitM);
                key.Value(ctx.Settings.ShowPredictedOrbits ? m_PredictionRevision : std::uint64_t{0});
                key.Value(pathRevision);
                for (const auto* lines : {&m_Radii, &m_BodyOrbits})
                {
                    for (const auto& segment : *lines)
                    {
                        key.Value(segment.A);
                        key.Value(segment.B);
                        key.Value(segment.Color);
                    }
                }
                if (hole)
                {
                    key.Value(primary->first);
                    key.Value(primary->second.Position);
                    key.Value(hole->Mass);
                    key.Value(hole->SpinAxis);
                    key.Value(BlackHoleSignedSpin(*hole));
                    key.Value(ctx.ViewCamera.GetFov());
                    key.Value(ctx.TraceExtent.height);
                }
                const auto digest = key.Digest();

                if (!m_CacheValid || digest != m_CacheKey)
                {
                    m_Raster.clear();
                    for (const auto& segment : m_Radii) m_Raster.push_back({ctx.Frame.ToRender(segment.A), ctx.Frame.ToRender(segment.B), segment.Color});
                    m_Render.clear();
                    if (ctx.Settings.ShowPredictedOrbits)
                    {
                        for (const auto& segment : m_Predictions) m_Render.push_back({ctx.Frame.ToRender(segment.A), ctx.Frame.ToRender(segment.B), segment.Color});
                    }
                    for (const auto& segment : m_BodyOrbits) m_Render.push_back({ctx.Frame.ToRender(segment.A), ctx.Frame.ToRender(segment.B), segment.Color});
                    if (ctx.Settings.ShowObjectPaths)
                    {
                        std::scoped_lock lock(m_Mutex);
                        const auto append = [&](const auto& histories, const glm::vec3& color)
                        {
                            for (const auto& [guid, history] : histories)
                            {
                                for (std::size_t i = 1; i < history.size(); ++i)
                                    m_Render.push_back({ctx.Frame.ToRender(history[i - 1]), ctx.Frame.ToRender(history[i]), color});
                            }
                        };
                        append(m_Tracker.MeshHistories(), kMeshColor);
                        append(m_Tracker.SphereHistories(), kSphereColor);
                    }
                    if (hole)
                    {
                        // Object paths record a point per tick; 1 % of M is far below anything visible
                        SimplifyTrails(m_Render, 0.01f * ctx.Frame.GeometricMass(hole->Mass), m_Simplified);
                        m_Render.swap(m_Simplified);
                    }

                    m_TrailsActive = false;
                    if (hole && !m_Render.empty())
                    {
                        const glm::vec3 axis = EffectiveSpinAxis(hole->SpinAxis, BlackHoleSignedSpin(*hole));
                        const glm::vec3 center = ctx.Frame.ToRender(primary->second.Position);
                        const float radius = kTracerIntegrationRadius * ctx.Frame.GeometricMass(hole->Mass);
                        // Line half-width: ~0.9 trace pixels, as an angle
                        const float fov = glm::radians(ctx.ViewCamera.GetFov());
                        const float halfWidth = 0.9f * 2.0f * std::tan(0.5f * fov) / static_cast<float>(std::max(ctx.TraceExtent.height, 1u));
                        const float pad = halfWidth * (glm::length(center) + radius);
                        BuildTracedTrails(m_Res.Trails, m_Render, center, axis, radius, pad, m_Raster);
                        m_TrailsHalfWidth = halfWidth;
                        m_TrailsActive = !m_Res.Trails.Segments.empty();
                        ++m_Res.TrailsRevision;
                        SignatureHasher content;
                        content.Span<TracedTrailSegment>(m_Res.Trails.Segments);
                        content.Span<TrailCell>(m_Res.Trails.Cells);
                        content.Span<std::uint32_t>(m_Res.Trails.Coarse);
                        content.Span<std::uint32_t>(m_Res.Trails.CellSegments);
                        m_Res.TrailsHash = content.Digest();
                    }
                    else
                    {
                        m_Raster.insert(m_Raster.end(), m_Render.begin(), m_Render.end());
                    }
                    m_CacheKey = digest;
                    m_CacheValid = true;
                }
                if (m_TrailsActive)
                {
                    m_Res.TrailAngularHalfWidth = m_TrailsHalfWidth;
                    m_Res.TrailsActive = true;
                }
                raster = m_Raster;

                // A moving camera sees the traced image aberrated; the rasterised lines follow it
                const auto observer = MovingCameraObserver(ctx);
                const glm::dvec3 camera = ctx.ViewCamera.GetPosition();
                const auto place = [&](const glm::vec3& point)
                {
                    return observer ? ctx.Frame.ToRender(AberrateForCamera(*observer, camera, ctx.Frame.ToWorld(point))) : point;
                };
                auto& vertices = m_Res.OverlayVertices;
                vertices.reserve(raster.size() * 12);
                for (const auto& segment : raster)
                {
                    const glm::vec3 a = place(segment.A);
                    const glm::vec3 b = place(segment.B);
                    const glm::vec3 c = segment.Color;
                    vertices.insert(vertices.end(), {a.x, a.y, a.z, c.r, c.g, c.b, b.x, b.y, b.z, c.r, c.g, c.b});
                }
            }

        private:
            void UpdatePredictions(const GPP::Scene& scene, const float span, const std::uint64_t exclude)
            {
                // A re-launched body starts again at λ = 0, so position is part of the key
                std::vector<std::array<double, 4>> key;
                for (auto [entity, body] : scene.Registry().view<const GeodesicBodyComponent>().each())
                {
                    const bool moving = body.Status == GeodesicBodyStatus::FreeFall;
                    key.push_back({static_cast<double>(scene.GuidOf(entity)), moving ? body.State.Lambda : -1.0, body.State.R,
                                   body.State.Phi});
                }
                if (key == m_PredictionKey && span == m_PredictionSpan && exclude == m_PredictionExclude) return;
                m_PredictionKey = std::move(key);
                m_PredictionSpan = span;
                m_PredictionExclude = exclude;
                m_Predictions = PredictedOrbitsOverlay(scene, span, 240, exclude);
                ++m_PredictionRevision;
            }

            RenderResources& m_Res;
            ObjectPathTracker& m_Tracker;
            std::mutex& m_Mutex;
            std::vector<OverlaySegment> m_Predictions;
            std::uint64_t m_PredictionRevision{0};
            std::vector<OverlaySegment> m_Radii;
            std::vector<OverlaySegment> m_BodyOrbits;
            std::vector<RenderSegment> m_Render;
            std::vector<RenderSegment> m_Simplified;
            std::vector<RenderSegment> m_Raster;
            std::uint64_t m_CacheKey{0};
            bool m_CacheValid{false};
            bool m_TrailsActive{false};
            float m_TrailsHalfWidth{0.0f};
            std::vector<std::array<double, 4>> m_PredictionKey;
            float m_PredictionSpan{0.0f};
            std::uint64_t m_PredictionExclude{0};
        };

        // Draws the rasterised overlay lines OverlayGeometryStage prepared.
        class OverlayLineStage final : public IRenderStage
        {
        public:
            OverlayLineStage(RenderResources& res, DebugLines& lines) : m_Res(res), m_Lines(lines) {}

            [[nodiscard]] std::string_view Name() const override { return "OverlayLines"; }
            [[nodiscard]] bool RasterOverlay() const override { return true; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override
            {
                return settings.ShowObjectPaths || settings.ShowCharacteristicRadii || settings.ShowPredictedOrbits
                       || settings.ShowTidalAxes || settings.ShowBodyOrbits || settings.ShowWormholeEmbedding;
            }
            [[nodiscard]] bool EnabledFor(const RenderFrameContext& ctx) const override
            {
                return Enabled(ctx.Settings) || !ctx.Inputs.ExtraLines.empty();
            }

            void Record(RenderFrameContext& ctx) override
            {
                const auto& vertices = m_Res.OverlayVertices;
                if (vertices.empty()) return;
                m_Lines.EnsurePipeline(m_Res, ctx.ColorFormat);
                if (!m_Lines.Pipeline) return;
                m_Res.Signature.Span<float>(vertices);
                m_Lines.Upload(m_Res, m_Buffer, vertices);
                // 6 floats (pos+color) per vertex, 2 vertices per segment
                RecordLinePass(ctx, "OverlayLines", m_Lines, m_Buffer.get(), static_cast<std::uint32_t>(vertices.size() / 6));
            }

        private:
            RenderResources& m_Res;
            DebugLines& m_Lines;
            std::unique_ptr<VulkanBuffer> m_Buffer;
        };

        class MeshStage final : public IRenderStage
        {
        public:
            explicit MeshStage(RenderResources& res) : m_Res(res)
            {
                m_CameraBuffer = std::make_unique<VulkanBuffer>(
                    res.Device, MakeUniformBufferSpecification(sizeof(MeshCameraParamsGpu)), res.Logger);
            }

            [[nodiscard]] std::string_view Name() const override { return "Meshes"; }
            [[nodiscard]] bool RasterOverlay() const override { return true; }
            [[nodiscard]] bool Enabled(const RenderSettings& settings) const override
            {
                return settings.RenderMeshes && !m_Res.MeshTrace.Active;
            }

            void Record(RenderFrameContext& ctx) override
            {
                if (ctx.DepthTarget == kInvalidRenderGraphHandle) return;
                const auto& caps = m_Res.Device->GetCapabilities();
                const bool shadows = m_Res.Mesh->ShadowsAvailable();
                if (!m_Pipeline || m_ColorFormat != ctx.ColorFormat || m_DepthFormat != ctx.DepthFormat)
                {
                    m_Pipeline = MakeRasterPipeline(m_Res, ctx.ColorFormat, ctx.DepthFormat, false,
                                                    vk::PrimitiveTopology::eTriangleList, "mesh.vert", "mesh.frag",
                                                    "mesh overlay",
                                                    MeshShaderDefines(caps, GltfTextureCapacity(caps), shadows));
                    m_ColorFormat = ctx.ColorFormat;
                    m_DepthFormat = ctx.DepthFormat;
                }
                auto frame = m_Res.Mesh->Prepare(ctx.Graph, ctx.Scene, ctx.Frame, ctx.Settings, shadows,
                                                 *m_Res.DummyWhiteTexture);
                HashMeshFrame(m_Res.Signature, frame);
                if (!m_Pipeline || frame.Draws.empty() || (shadows && !frame.HasTlas)) return;

                MeshCameraParamsGpu params{};
                params.View = ctx.ViewCamera.GetViewMatrix(ctx.Frame);
                params.Projection = ctx.ViewCamera.GetProjectionMatrix();
                params.CameraPos = ctx.Frame.ToRender(ctx.ViewCamera.GetPosition());
                params.ToneMapping = static_cast<std::int32_t>(ctx.Settings.ToneMapping);
                m_Res.Signature.Value(params);
                m_CameraBuffer->Upload(&params, sizeof(params));
                const Frustum frustum = MakeFrustum(params.Projection * params.View);

                const auto device = m_Res.Device;
                const auto meshPipeline = m_Pipeline;
                auto* cameraBuffer = m_CameraBuffer.get();
                auto* exposure = m_Res.ExposureImage.get();
                ctx.Graph.AddGraphicsPass(
                    "Meshes", {}, {},
                    {RenderGraphAttachment{.Handle = ctx.ColorTarget, .LoadOp = vk::AttachmentLoadOp::eLoad}},
                    RenderGraphAttachment{.Handle = ctx.DepthTarget, .LoadOp = vk::AttachmentLoadOp::eLoad},
                    [device, meshPipeline, cameraBuffer, exposure, frustum, frame = std::move(frame)](
                        const vk::CommandBuffer cmd, RenderGraph& g)
                    {
                        const auto pipeline = meshPipeline->GetPipeline();
                        if (!pipeline) return;
                        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->GetPipeline());

                        const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                        const auto bindings = meshPipeline->GetReflection().descriptorBindings;
                        const auto has = [&bindings](const std::uint32_t binding)
                        {
                            return std::ranges::any_of(bindings, [binding](const auto& b) { return b.set == 0 && b.binding == binding; });
                        };
                        DescriptorSetWriter writer(device->GetDevice());
                        writer.WriteUniformBuffer(set, 0, cameraBuffer->GetBuffer());
                        if (has(1)) writer.WriteStorageBuffer(set, 1, frame.Materials);
                        if (has(2)) writer.WriteCombinedImageSampler(set, 2, exposure->GetImageView(), exposure->GetSampler(),
                                                                     vk::ImageLayout::eGeneral);
                        if (has(3)) writer.WriteCombinedImageSamplers(set, 3, *frame.Textures);
                        if (has(4)) writer.WriteStorageBuffer(set, 4, frame.Lights);
                        if (has(5)) writer.WriteUniformBuffer(set, 5, frame.LightParams);
                        if (has(6)) writer.WriteAccelerationStructure(set, 6, frame.Tlas);
                        if (has(7)) writer.WriteStorageBuffer(set, 7, frame.Dfg);
                        writer.Update();
                        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline->GetLayout(), 0, set, {});

                        for (const auto& draw : frame.Draws)
                        {
                            if (!SphereInFrustum(frustum, draw.Bounds)) continue;
                            MeshPushConstantsGpu push{};
                            push.Model = draw.Model;
                            push.ExtraAddress = draw.Primitive->ExtraBuffer.GetDeviceAddress();
                            push.MaterialIndex = draw.MaterialIndex;
                            cmd.pushConstants(pipeline->GetLayout(),
                                              vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                              0, sizeof(push), &push);

                            BindVertexBuffer(cmd, draw.Primitive->VertexBuffer.GetBuffer());
                            BindIndexBuffer(cmd, draw.Primitive->IndexBuffer.GetBuffer());
                            cmd.drawIndexed(draw.Primitive->IndexCount, 1, 0, 0, 0);
                        }
                    });
            }

        private:
            RenderResources& m_Res;
            std::shared_ptr<ShaderPipeline> m_Pipeline;
            vk::Format m_ColorFormat{vk::Format::eUndefined};
            vk::Format m_DepthFormat{vk::Format::eUndefined};
            std::unique_ptr<VulkanBuffer> m_CameraBuffer;
        };
    }

    struct RenderPipeline::Impl
    {
        RenderResources Res;
        ObjectPathTracker Paths;
        std::mutex PathMutex;
        DebugLines Lines;
        std::chrono::steady_clock::time_point StartTime{std::chrono::steady_clock::now()};
        std::vector<std::unique_ptr<IRenderStage>> Stages;
        TraceStage* Trace = nullptr;
        AccumulationPlanner Planner;
        std::atomic<std::uint32_t> RefinementSamples{0};
        std::atomic<std::uint32_t> RefinementMax{0};
        std::atomic<bool> RefinementIdle{false};
        mutable std::mutex RecordedMutex;
        std::vector<std::string> Recorded;
        bool Initialized = false;
        std::chrono::steady_clock::time_point InitializeStart{};
        mutable std::atomic<bool> ReadyLogged{false};

        // A/B split (BuildCompare): the right side's pipeline, its colour and depth targets, and the pass that lays
        // it over the left side. Created the first time a split is drawn.
        std::unique_ptr<RenderPipeline> Compare;
        std::unique_ptr<VulkanImage> CompareColor;
        std::unique_ptr<VulkanImage> CompareDepth;
        vk::ImageLayout CompareLayout{vk::ImageLayout::eUndefined};
        std::shared_ptr<ShaderPipeline> SplitPipeline;
        vk::Format SplitFormat{vk::Format::eUndefined};
        bool WasComparing = false;
    };

    RenderPipeline::RenderPipeline(std::shared_ptr<Renderer> renderer, std::shared_ptr<IFileSystem> fileSystem,
                                   std::shared_ptr<EventDispatcher> dispatcher, std::shared_ptr<Logger> logger,
                                   std::shared_ptr<MeshCache> meshes)
        : m_Impl(std::make_unique<Impl>())
    {
        m_Impl->Res.Renderer = std::move(renderer);
        m_Impl->Res.FileSystem = std::move(fileSystem);
        m_Impl->Res.Dispatcher = std::move(dispatcher);
        m_Impl->Res.Logger = std::move(logger);
        m_Impl->Res.Meshes = std::move(meshes);
    }

    RenderPipeline::~RenderPipeline() = default;

    void RenderPipeline::Initialize()
    {
        auto& impl = *m_Impl;
        auto& res = impl.Res;
        impl.InitializeStart = std::chrono::steady_clock::now();
        res.Device = res.Renderer->GetDevice();
        res.UploadPool = std::make_unique<VulkanCommandPool>(res.Device, res.Logger, res.Device->GetQueueIndices().Graphics);
        const auto queue = res.Device->GetBackgroundQueue();
        res.Mesh = std::make_unique<MeshScene>(res.Device, res.Meshes, res.Logger, *res.UploadPool);

        // Before the trace: it hands the lensed part of the trails to the tracer
        impl.Stages.push_back(std::make_unique<OverlayGeometryStage>(res, impl.Paths, impl.PathMutex));
        auto trace = std::make_unique<TraceStage>(res);
        trace->Initialize();
        impl.Trace = trace.get();
        impl.Stages.push_back(std::move(trace));
        impl.Stages.push_back(std::make_unique<AccumulateStage>(res));
        impl.Stages.push_back(std::make_unique<ExposureStage>(res, impl.StartTime));
        impl.Stages.push_back(std::make_unique<BloomStage>(res));
        impl.Stages.push_back(std::make_unique<LensFlareStage>(res));
        impl.Stages.push_back(std::make_unique<CompositeStage>(res));
        impl.Stages.push_back(std::make_unique<GravityGridStage>(res));
        impl.Stages.push_back(std::make_unique<PhysicsDebugStage>(res, impl.Lines));
        impl.Stages.push_back(std::make_unique<OverlayLineStage>(res, impl.Lines));
        impl.Stages.push_back(std::make_unique<MeshStage>(res));

        res.BlackbodyLut = GenerateBlackbodyLut(res.Device, *res.UploadPool, queue, res.Logger);
        res.HrDiagramLut = GenerateHrDiagramLut(res.Device, *res.UploadPool, queue, res.Logger);
        res.Skybox = LoadSkyboxTexture(res.Device, *res.UploadPool, queue, res.FileSystem,
                                       "assets/backgrounds/space.hdr", res.Logger);
        res.DummyWhiteTexture = GenerateSolidColorTexture(res.Device, *res.UploadPool, queue, glm::vec4(1.0f), res.Logger);
        res.Textures = std::make_shared<TextureCache>(res.Device, res.FileSystem, res.Logger);
        impl.Initialized = true;
    }

    void RenderPipeline::RecordObjectPaths(const Scene& scene)
    {
        GPP_ZONE("Paths.Record");
        std::scoped_lock lock(m_Impl->PathMutex);
        m_Impl->Paths.RecordPositions(scene);
    }

    void RenderPipeline::ClearObjectPaths()
    {
        std::scoped_lock lock(m_Impl->PathMutex);
        m_Impl->Paths.Clear();
    }

    void RenderPipeline::Build(RenderGraph& graph, const RenderInputs& inputs)
    {
        GPP_ZONE("Pipeline.Build");
        auto& impl = *m_Impl;
        if (inputs.Compare && impl.Initialized && inputs.Scene && graph.GetPrimaryColorTarget() != kInvalidRenderGraphHandle)
        {
            BuildCompare(graph, inputs);
            impl.WasComparing = true;
            return;
        }
        // Leaving a split: the left side's planner may be idle, but the right half must be drawn over once
        BuildSingle(graph, inputs, std::exchange(impl.WasComparing, false));
    }

    // Two pipelines share the graph: the right side (B) renders into its own targets first, then the left side (A)
    // into the real ones, then the split pass lays B over A right of the divider. When B changed, A is drawn even
    // if its own planner would skip the frame, so B's passes are never discarded with A's; when only A changed, B's
    // image from an earlier frame is reused. Accumulation is off on both sides.
    void RenderPipeline::BuildCompare(RenderGraph& graph, const RenderInputs& inputs)
    {
        auto& impl = *m_Impl;
        auto& res = impl.Res;
        const auto colorTarget = graph.GetPrimaryColorTarget();
        const auto depthTarget = graph.GetPrimaryDepthTarget();
        const auto extent = graph.GetImageExtent(colorTarget);
        if (extent.width == 0 || extent.height == 0) return;
        const auto colorFormat = graph.GetImageFormat(colorTarget);

        if (!impl.Compare)
        {
            impl.Compare = std::make_unique<RenderPipeline>(res.Renderer, res.FileSystem, res.Dispatcher, res.Logger, res.Meshes);
            impl.Compare->Initialize();
            res.Logger->Info("RenderPipeline: A/B split pipeline created");
        }
        const auto matches = [&](const std::unique_ptr<VulkanImage>& image, const vk::Format format)
        {
            if (!image) return false;
            const auto& spec = image->GetSpecification();
            return spec.extent.width == extent.width && spec.extent.height == extent.height && spec.format == format;
        };
        if (!matches(impl.CompareColor, colorFormat))
        {
            impl.CompareColor = std::make_unique<VulkanImage>(
                res.Device,
                VulkanImageSpecification{.extent = {extent.width, extent.height, 1}, .format = colorFormat,
                                         .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
                                         .aspectMask = vk::ImageAspectFlagBits::eColor, .createSampler = true,
                                         .samplerFilter = vk::Filter::eNearest,
                                         .samplerAddressMode = vk::SamplerAddressMode::eClampToEdge,
                                         .debugName = "CompareColor"},
                res.Logger);
            impl.CompareLayout = vk::ImageLayout::eUndefined;
        }
        RenderGraphHandle compareDepth = kInvalidRenderGraphHandle;
        if (depthTarget != kInvalidRenderGraphHandle)
        {
            const auto depthFormat = graph.GetImageFormat(depthTarget);
            if (!matches(impl.CompareDepth, depthFormat))
            {
                impl.CompareDepth = std::make_unique<VulkanImage>(
                    res.Device,
                    VulkanImageSpecification{.extent = {extent.width, extent.height, 1}, .format = depthFormat,
                                             .usage = vk::ImageUsageFlagBits::eDepthStencilAttachment,
                                             .aspectMask = GetImageAspectMask(depthFormat), .debugName = "CompareDepth"},
                    res.Logger);
            }
            // B's composite clears its depth, nothing of it is kept between frames
            compareDepth = graph.ImportImage("Compare.Depth", *impl.CompareDepth, vk::ImageLayout::eUndefined);
        }
        const auto compareColor = graph.ImportImage("Compare.Color", *impl.CompareColor, impl.CompareLayout);

        RenderInputs right = inputs;
        right.Settings = *inputs.Compare;
        right.Settings.Accumulate = false;
        right.Compare.reset();
        graph.SetPrimaryColorTarget(compareColor);
        graph.SetPrimaryDepthTarget(compareDepth);
        const bool rightDrawn = impl.Compare->BuildSingle(graph, right, false);
        graph.SetPrimaryColorTarget(colorTarget);
        graph.SetPrimaryDepthTarget(depthTarget);
        if (!rightDrawn && impl.CompareLayout == vk::ImageLayout::eUndefined) return; // nothing to show yet

        RenderInputs left = inputs;
        left.Settings.Accumulate = false;
        left.Compare.reset();
        if (!BuildSingle(graph, left, rightDrawn || !impl.WasComparing)) return;

        if (!impl.SplitPipeline || impl.SplitFormat != colorFormat)
        {
            impl.SplitPipeline = MakeRasterPipeline(res, colorFormat, vk::Format::eUndefined, false,
                                                    vk::PrimitiveTopology::eTriangleList, "blackhole_display.vert",
                                                    "compare_split.frag", "compare split");
            impl.SplitFormat = colorFormat;
        }
        const auto device = res.Device;
        const auto split = impl.SplitPipeline;
        const auto* image = impl.CompareColor.get();
        struct { float Split; float HalfLine; } push{std::clamp(inputs.Settings.CompareSplit, 0.0f, 1.0f),
                                                       1.0f / static_cast<float>(std::max(extent.width, 1u))};
        graph.BeginScope("CompareSplit");
        graph.AddGraphicsPass(
            "CompareSplit", {RenderGraphImageUse{.Handle = compareColor, .Layout = vk::ImageLayout::eShaderReadOnlyOptimal}}, {},
            {RenderGraphAttachment{.Handle = colorTarget, .LoadOp = vk::AttachmentLoadOp::eLoad}}, std::nullopt,
            [device, split, image, push](const vk::CommandBuffer cmd, RenderGraph& g)
            {
                const auto pipeline = split->GetPipeline();
                if (!pipeline) return;
                cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->GetPipeline());
                const auto set = g.AllocateDescriptorSet(pipeline->GetDescriptorSetLayouts()[0]);
                DescriptorSetWriter(device->GetDevice())
                    .WriteCombinedImageSampler(set, 0, image->GetImageView(), image->GetSampler(),
                                               vk::ImageLayout::eShaderReadOnlyOptimal)
                    .Update();
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline->GetLayout(), 0, set, {});
                cmd.pushConstants(pipeline->GetLayout(), vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
                cmd.draw(3, 1, 0, 0);
            });
        graph.EndScope();
        impl.CompareLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    bool RenderPipeline::BuildSingle(RenderGraph& graph, const RenderInputs& inputs, const bool keepWhenIdle)
    {
        auto& impl = *m_Impl;
        auto& res = impl.Res;
        const auto colorTarget = graph.GetPrimaryColorTarget();
        if (!impl.Initialized || !inputs.Scene || colorTarget == kInvalidRenderGraphHandle) return false;
        const auto extent = graph.GetImageExtent(colorTarget);
        if (extent.width == 0 || extent.height == 0) return false;

        Camera camera = inputs.ViewCamera;
        camera.SetAspect(static_cast<float>(extent.width) / static_cast<float>(extent.height));
        const RenderFrame frame = RenderFrame::ForScene(*inputs.Scene, inputs.Settings.LengthUnit, camera.GetPosition());

        const auto depthTarget = graph.GetPrimaryDepthTarget();
        const auto depthFormat = depthTarget != kInvalidRenderGraphHandle ? graph.GetImageFormat(depthTarget)
                                                                         : vk::Format::eUndefined;

        const auto traceExtent = ScaledTraceExtent(extent, inputs.Settings.ResolutionScale);
        const bool accumulate = inputs.Settings.Accumulate && inputs.Interactive && inputs.Settings.Debug == DebugView::None;
        if (res.TraceExtent.width != traceExtent.width || res.TraceExtent.height != traceExtent.height || !res.RaytraceImage)
        {
            CreateOrResize(res, res.RaytraceImage, traceExtent, "ViewportRaytrace");
            CreateOrResize(res, res.BloomBrightImage, traceExtent, "ViewportBloomBright");
            CreateOrResize(res, res.BloomBlurImages[0], traceExtent, "ViewportBloomBlur0");
            CreateOrResize(res, res.BloomBlurImages[1], traceExtent, "ViewportBloomBlur1");
            CreateOrResize(res, res.LensFlareImage, traceExtent, "ViewportLensFlare");
            res.TraceExtent = traceExtent;
        }
        if (accumulate)
        {
            const auto history = res.HistoryImage ? res.HistoryImage->GetSpecification().extent : vk::Extent3D{};
            if (!res.HistoryImage || history.width != traceExtent.width || history.height != traceExtent.height)
                CreateOrResize(res, res.HistoryImage, traceExtent, "ViewportHistory");
        }
        if (!res.ExposureImage) CreateOrResize(res, res.ExposureImage, vk::Extent3D{1, 1, 1}, "ViewportExposure");
        res.BloomResult = res.BloomBlurImages[0].get();
        res.MeshTrace = {};
        res.TrailsActive = false;
        res.Textures->SetMaxSize(static_cast<std::uint32_t>(std::max(inputs.Settings.BodyTextureMaxSize, 0)));
        { GPP_ZONE("Textures.Update"); res.Textures->Update(*res.UploadPool, res.Device->GetBackgroundQueue()); }
        res.Meshes->Update();
        if (res.Mesh) res.Mesh->Update();
        res.OverlayVertices.clear();

        // A debug view shows the tracer's raw output: no glow, flare, smoothing or tone mapping on top of it
        RenderSettings settings = inputs.Settings;
        settings.Accumulate = accumulate;
        if (settings.Debug != DebugView::None)
        {
            settings.Bloom = false;
            settings.BloomDebug = false;
            settings.LensFlare = false;
            settings.Fxaa = false;
            settings.ToneMapping = ToneMap::None;
        }

        RenderFrameContext context{
            .Graph = graph, .Resources = res, .Inputs = inputs, .Settings = settings, .Frame = frame,
            .ViewCamera = camera, .Scene = *inputs.Scene,
            .ColorTarget = colorTarget, .DepthTarget = depthTarget,
            .ColorFormat = graph.GetImageFormat(colorTarget), .DepthFormat = depthFormat,
            .DisplayExtent = extent, .TraceExtent = traceExtent,
            .GroupsX = (traceExtent.width + 15u) / 16u, .GroupsY = (traceExtent.height + 15u) / 16u};

        auto& signature = res.Signature;
        signature.Reset();
        signature.Value(extent);
        signature.Value(traceExtent);
        signature.Value(camera.GetPosition());
        signature.Value(camera.GetFront());
        signature.Value(camera.GetUp());
        signature.Value(camera.GetRight());
        signature.Value(camera.GetFov());
        signature.Value(inputs.ObserverGuid);
        signature.Value(inputs.SceneKey);
        HashSettings(signature, settings);

        std::vector<std::string> recorded;
        for (const auto& stage : impl.Stages)
        {
            if (!stage->EnabledFor(context)) continue;
            if (settings.Stage != StageView::Final && stage->RasterOverlay()) continue;
            ProfileZone stageZone(Profiler::IsEnabled() ? Profiler::Intern(std::format("Stage.{}", stage->Name())) : "Stage");
            graph.BeginScope(std::string(stage->Name()));
            stage->Record(context);
            graph.EndScope();
            recorded.emplace_back(stage->Name());
        }
        {
            std::scoped_lock lock(impl.RecordedMutex);
            impl.Recorded = std::move(recorded);
        }

        HashPipelines(signature, res);
        if (inputs.Interactive)
        {
            res.Plan = impl.Planner.Next({.Signature = signature.Digest(), .Accumulate = settings.Accumulate,
                                          .MaxSamples = static_cast<std::uint32_t>(std::max(settings.AccumulateMax, 1)),
                                          .Settled = impl.Trace->Settled()});
        }
        else
        {
            impl.Planner.Reset();
            res.Plan = {};
        }
        impl.RefinementSamples.store(res.Plan.Samples, std::memory_order_relaxed);
        impl.RefinementMax.store(settings.Accumulate ? static_cast<std::uint32_t>(std::max(settings.AccumulateMax, 1)) : 0,
                                 std::memory_order_relaxed);
        impl.RefinementIdle.store(!res.Plan.Render, std::memory_order_relaxed);
        if (!res.Plan.Render)
        {
            if (keepWhenIdle) return true;
            graph.DiscardPasses();
            return false;
        }
        if (res.Plan.Accumulate) impl.Trace->ApplyJitter(res.Plan.Jitter);
        return true;
    }

    bool RenderPipeline::AllStagesReady() const
    {
        const bool ready = !m_Impl->Stages.empty()
                           && std::ranges::all_of(m_Impl->Stages, [](const auto& stage) { return stage->Ready(); });
        if (ready && !m_Impl->ReadyLogged.exchange(true))
        {
            const auto elapsed = std::chrono::steady_clock::now() - m_Impl->InitializeStart;
            m_Impl->Res.Logger->Info("Render pipelines ready in {} ms",
                                     std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        }
        return ready;
    }

    std::optional<std::string> RenderPipeline::FirstFailure() const
    {
        for (const auto& stage : m_Impl->Stages)
        {
            if (auto failure = stage->Failure()) return failure;
        }
        return std::nullopt;
    }

    const GpuCapabilities& RenderPipeline::Capabilities() const
    {
        return m_Impl->Res.Device->GetCapabilities();
    }

    RefinementStatus RenderPipeline::Refinement() const
    {
        return {m_Impl->RefinementSamples.load(std::memory_order_relaxed), m_Impl->RefinementMax.load(std::memory_order_relaxed),
                m_Impl->RefinementIdle.load(std::memory_order_relaxed)};
    }

    std::vector<std::string> RenderPipeline::LastRecordedStages() const
    {
        std::scoped_lock lock(m_Impl->RecordedMutex);
        return m_Impl->Recorded;
    }
}
