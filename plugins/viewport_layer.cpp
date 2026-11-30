import GPP;
import MoleHole;
import vulkan;
import glm;
import std;

#include <gpp/hot_reload_export.h>

using namespace GPP;
using namespace MoleHole;

namespace
{
    ImGuizmo::OPERATION ToImGuizmoOperation(GizmoOperation operation)
    {
        switch (operation)
        {
        case GizmoOperation::Translate: return ImGuizmo::TRANSLATE;
        case GizmoOperation::Rotate: return ImGuizmo::ROTATE;
        case GizmoOperation::Scale: return ImGuizmo::SCALE;
        }
        return ImGuizmo::TRANSLATE;
    }

    struct ViewportFrameParams
    {
        Camera ViewCamera;
        RenderSettings Render;
        std::uint64_t ObserverGuid = 0; // possessed scene camera entity, for a camera riding a Geodesic Body
        std::uint64_t SceneKey = 0;
        std::uint64_t SceneId = 0;
        bool Interactive = true;
        std::optional<RenderSettings> Compare; // right side of the A/B split
        std::shared_ptr<const std::vector<OverlaySegment>> ExtraLines; // ray inspector path
    };

    struct SimBinding
    {
        std::shared_ptr<SimulationRunner> Runner;
        std::shared_ptr<PlaySession> Play = std::make_shared<PlaySession>();
    };

    // Camera, picking, gizmos and scene switching; the drawing itself is the RenderPipeline's
    struct ViewportLayer final : public HotReloadableLayer
    {
        using Dependencies =
            std::tuple<Logger, Renderer, IFileSystem, EventDispatcher, SceneManager, InputState, UiState,
                       AppStateService, RenderSettingsService, AppPaths, AssetDirectories>;

        ViewportLayer(const std::shared_ptr<Logger>& logger,
                      const std::shared_ptr<Renderer>& renderer,
                      const std::shared_ptr<IFileSystem>& fileSystem,
                      const std::shared_ptr<EventDispatcher>& dispatcher,
                      const std::shared_ptr<SceneManager>& scenes,
                      const std::shared_ptr<InputState>& input,
                      const std::shared_ptr<UiState>& uiState,
                      const std::shared_ptr<AppStateService>& appState,
                      const std::shared_ptr<RenderSettingsService>& renderSettings,
                      const std::shared_ptr<AppPaths>& appPaths,
                      const std::shared_ptr<AssetDirectories>& assets)
            : HotReloadableLayer(logger), m_Renderer(renderer), m_Scenes(scenes), m_Input(input), m_UiState(uiState),
              m_Assets(assets), m_ScriptInput(dispatcher, input),
              m_AppState(appState), m_RenderSettings(renderSettings),
              m_Meshes(std::make_shared<MeshCache>(renderer, fileSystem, logger)),
              m_Loader(scenes, m_Meshes, logger),
              m_Pipeline(renderer, fileSystem, dispatcher, logger, m_Meshes),
              m_Export(renderer, uiState, appState, renderSettings, appPaths, logger, kViewportBufferId,
                       [this] { return m_Sim.Load()->Runner; }),
              m_Dispatcher(dispatcher)
        {
        }

        void OnAttach() override
        {
            m_AttachTime = std::chrono::steady_clock::now();
            MoleHole::RegisterComponents();
            if (!m_UiState->PendingNewScene && !m_UiState->PendingLoadTemplatePath.Pending())
            {
                BeginSceneLoad(StartupScenePath(), SceneLoader::Result::Kind::Startup);
            }

            m_Pipeline.Initialize();
            m_RenderSettings->SetCapabilities(m_Pipeline.Capabilities());
            m_Logger->Info("ViewportLayer attached");
        }

        void OnDetach() override
        {
            m_Loader.WaitIdle();
            CommitCamera();
            m_RenderSettings->HoldForReload();
            if (const auto sim = m_Sim.Load(); sim->Runner) sim->Runner->Stop();
            m_Logger->Info("ViewportLayer detached");
        }

        void OnUpdate(float deltaTime) override
        {
            GPP::ProfileZone updateZone("Viewport.Update");
            PollSceneLoad();
            CheckPendingSceneSwitch();
            UpdateCamera(deltaTime);
            TrackCamera();
            m_Export.Update();
            UpdateRenderSettings();
            auto render = m_RenderSettings->Effective();
            std::uint64_t sceneKey = 0;
            std::uint64_t sceneId = 0;
            if (const auto sim = m_Sim.Load(); sim->Runner)
            {
                ReportInitErrors(*sim->Runner);
                if (const auto gravity = sim->Runner->GetModule<GravitySimulationModule>())
                {
                    gravity->SetGravityMultiplier(m_UiState->GravityMultiplier);
                    gravity->SetPrecision(m_UiState->SimulationPrecision);
                }
                // Tick rate is a UI setting; the runner is told whenever it differs (also covers a
                // freshly started simulation).
                if (sim->Runner->GetTickRate() != m_UiState->SimulationTickRate)
                    sim->Runner->SetTickRate(m_UiState->SimulationTickRate);
                sim->Runner->SetFixedTimestep(m_UiState->SimulationFixedTimestep);
                const auto published = sim->Runner->AcquireSnapshot();
                SignatureHasher key;
                key.Pointer(sim->Runner.get());
                SignatureHasher id;
                id.Pointer(sim->Runner.get());
                sceneId = id.Digest();
                key.Value(published.Generation());
                sceneKey = key.Digest();
                SyncInputMap(*published, sceneId);
                RecordPaths(render.ShowObjectPaths, !sim->Runner->IsPaused(), sceneKey, *published);
                m_UiState->SceneState.Observe(published.ContentRevision());
                SyncBookmarkExtension(*sim->Runner, *published);
                if (m_UiState->PendingSelectGuid != 0 && published->IsValid(published->FindByGuid(m_UiState->PendingSelectGuid)))
                {
                    m_UiState->SelectedEntityGuid = std::exchange(m_UiState->PendingSelectGuid, 0);
                }
                const auto selected = m_UiState->SelectedEntityGuid;
                m_UiState->PinnedEntityGuid = ReconcilePin(m_UiState->PinnedEntityGuid, selected,
                                                           published->IsValid(published->FindByGuid(selected)));
            }
            const auto step = StepRefinement(render, sceneKey);
            render.ResolutionScale *= step.Scale;
            render.Accumulate = render.Accumulate && step.Accumulate;
            m_UiState->RenderScaleApplied = step.Scale;
            LogRefinement(step);
            PublishObserverReadout(render, sceneKey);
            const bool interactive = m_ActiveContext != RenderContext::Export;
            std::optional<RenderSettings> compare;
            if (render.Comparing())
            {
                auto resolved = ResolveCompareSettings(render, m_RenderSettings->Profiles());
                (void)SanitizeForDevice(resolved.Settings, m_RenderSettings->Capabilities());
                compare = std::move(resolved.Settings);
            }
            RequestFrameOnChange(sceneKey, interactive, step);
            m_FrameParams.Publish(ViewportFrameParams{m_Camera, std::move(render), m_ObserverGuid, sceneKey, sceneId, interactive,
                                                      std::move(compare), m_RayLines});
        }

        void OnRender() override
        {
            FixupPendingConvexHulls();
            const bool shadersReady = m_Pipeline.AllStagesReady();
            if (shadersReady && !std::exchange(m_ShadersReady, true))
            {
                m_Logger->Notifications()->Post(
                    NotificationKind::Success, "Shaders compiled",
                    std::format("Render pipelines ready ({:.1f} s)",
                                std::chrono::duration<double>(std::chrono::steady_clock::now() - m_AttachTime).count()),
                    0.0f, "shaders-ready");
            }
            m_Export.SetPipelinesReady(shadersReady);
            m_Export.SetPipelineFailure(m_Pipeline.FirstFailure());
        }

        void OnRenderGraph(RenderGraph& graph) override
        {
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return;
            const auto frameParams = m_FrameParams.Load();

            RenderInputs inputs;
            inputs.ViewCamera = frameParams->ViewCamera;
            inputs.Settings = frameParams->Render;
            inputs.Physics = sim->Runner->GetModule<PhysicsSimulationModule>();
            inputs.ObserverGuid = frameParams->ObserverGuid;
            inputs.SceneKey = frameParams->SceneKey;
            inputs.SceneId = frameParams->SceneId;
            inputs.Interactive = frameParams->Interactive;
            inputs.Compare = frameParams->Compare;
            if (frameParams->ExtraLines) inputs.ExtraLines = *frameParams->ExtraLines;
            const auto sceneLock = sim->Runner->AcquireSnapshot();
            inputs.Scene = &*sceneLock;
            m_Pipeline.Build(graph, inputs);
        }

        void OnUiRender() override
        {
            ImGuizmo::BeginFrame();
            if (!m_UiState->Edits.Take({EditAction::FrameSelected}).empty()) m_FocusRequest.store(true, std::memory_order_relaxed);
            const bool escRelease = m_ScriptInput.TakeEscRelease();
            const bool exitFocus = FocusExitRequested(
                m_FocusEscGrace, ImGui::IsKeyPressed(ImGuiKey_Escape, false), escRelease,
                ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
            if (exitFocus) m_UiState->ViewportFocusMode = false;
            const bool focusMode = m_UiState->ViewportFocusMode;
            ImGuiWindowFlags windowFlags = 0;
            if (focusMode)
            {
                const ImGuiViewport* main = ImGui::GetMainViewport();
                ImGui::SetNextWindowPos(main->Pos);
                ImGui::SetNextWindowSize(main->Size);
                if (!m_FocusShown) EnterFocusMode();
                windowFlags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings;
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
            }
            else if (m_FocusShown) ExitFocusMode();
            const bool viewportOpen = ImGui::Begin("Viewport", nullptr, windowFlags);
            if (focusMode) ImGui::PopStyleVar(3);
            m_UiState->ViewportVisible = viewportOpen;
            const bool viewportFocused =
                viewportOpen && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
            const bool scriptInput = m_ScriptInput.Captured();
            m_CameraKeysEnabled.store(viewportFocused && !ImGui::GetIO().WantTextInput && !scriptInput, std::memory_order_relaxed);
            m_CameraMouseHover.store(false, std::memory_order_relaxed);
            if (viewportFocused && !scriptInput)
            {
                if (!ImGui::GetIO().WantTextInput)
                {
                    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) m_UiState->Edits.Push(EditAction::FrameSelected);
                    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) m_UiState->Edits.Push(EditAction::Delete);
                    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C)) m_UiState->Edits.Push(EditAction::Copy);
                    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) m_UiState->Edits.Push(EditAction::Paste);
                    if (ImGui::IsKeyChordPressed(ImGuiKey_Home)) m_UiState->View.Push({ViewRequest::Kind::FrameAll});
                    for (int slot = 0; slot < static_cast<int>(kBookmarkSlots); ++slot)
                    {
                        const auto key = static_cast<ImGuiKey>(ImGuiKey_1 + slot);
                        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | key)) m_UiState->View.Push({ViewRequest::Kind::StoreBookmark, slot});
                        if (ImGui::IsKeyChordPressed(ImGuiMod_Alt | key)) m_UiState->View.Push({ViewRequest::Kind::RecallBookmark, slot});
                    }
                }
            }
            m_Renderer->SetBufferTargetVisible(m_LayerTarget.Id, viewportOpen || m_UiState->ExportActive);
            if (!viewportOpen)
            {
                UpdateScriptInput(false, false);
                m_UiState->ViewportScreenMin = {0.0f, 0.0f};
                m_UiState->ViewportScreenMax = {0.0f, 0.0f};
                ImGui::End();
                return;
            }

            const ImVec2 avail = ImGui::GetContentRegionAvail();
            if (!m_UiState->ExportActive && avail.x >= 1.0f && avail.y >= 1.0f)
            {
                m_Camera.SetAspect(avail.x / avail.y);
                m_Renderer->ResizeBufferTarget(
                    m_LayerTarget.Id,
                    glm::uvec2{static_cast<std::uint32_t>(avail.x), static_cast<std::uint32_t>(avail.y)});
            }

            if (const auto target = m_Renderer->GetRenderTargetInfo(m_LayerTarget.Id))
            {
                ImGui::Image(reinterpret_cast<ImTextureID>(target->ImGuiTexture), avail);
                const bool imageHovered = ImGui::IsItemHovered();
                const bool scriptCaptured = UpdateScriptInput(viewportFocused, imageHovered);
                m_CameraMouseHover.store(imageHovered && !scriptCaptured, std::memory_order_relaxed);
                if (imageHovered && !scriptCaptured) m_PendingScroll.fetch_add(ImGui::GetIO().MouseWheel, std::memory_order_relaxed);
                if (imageHovered && scriptCaptured) m_ScriptInput.AddScroll(ImGui::GetIO().MouseWheel);
                const ImVec2 min = ImGui::GetItemRectMin();
                const ImVec2 max = ImGui::GetItemRectMax();
                m_UiState->ViewportScreenMin = {min.x, min.y};
                m_UiState->ViewportScreenMax = {max.x, max.y};
                if (m_UiState->ShowRenderStats)
                    DrawRenderStatsOverlay(min, m_Renderer->GetBufferTargetStats(kViewportBufferId), *m_RenderSettings,
                                           m_UiState->RenderScaleApplied, m_Pipeline.Refinement(), m_LastStep);

                DrawFlySpeedReadout(min, max);
                DrawScriptInputBadge(min, max, scriptCaptured);
                DrawStageLabels(min, max);
                m_UiState->ViewportToolbarLeft = max.x;
                if (!m_UiState->ExportActive)
                {
                    const bool splitHovered = DrawCompareDivider(min, max, imageHovered);
                    const bool toolbarHovered = !focusMode && (RenderGizmoToolbar(min, max) || DrawAxisGizmo(min, max));
                    const bool inspectorHovered = DrawRayInspection(min, max);
                    if (!scriptCaptured) UpdateGizmoAndPicking(min, max, imageHovered, toolbarHovered || splitHovered || inspectorHovered);
                }
            }
            else
            {
                UpdateScriptInput(false, false);
                ImGui::TextUnformatted("Viewport buffer not ready yet.");
            }

            if (m_UiState->ExportActive)
            {
                ImGui::SetCursorPos(ImVec2(8, std::max(ImGui::GetFrameHeight() + 8.0f, ImGui::GetWindowHeight() - 112.0f)));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.6f));
                ImGui::BeginChild("##ExportProgress", ImVec2(300, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                                  ImGuiWindowFlags_NoScrollbar);
                ImGui::TextUnformatted(m_UiState->ExportStatus.c_str());
                ImGui::ProgressBar(m_UiState->ExportProgress, ImVec2(-1, 0));
                ImGui::TextUnformatted(
                    FormatExportTiming(m_UiState->ExportElapsedSeconds, m_UiState->ExportRemainingSeconds).c_str());
                if (ImGui::Button("Cancel")) m_UiState->ExportCancelRequested = true;
                ImGui::EndChild();
                ImGui::PopStyleColor();
            }

            ImGui::End();
        }

    private:
        void EnterFocusMode()
        {
            m_FocusShown = true;
            std::size_t size = 0;
            const char* ini = ImGui::SaveIniSettingsToMemory(&size);
            m_FocusLayout.assign(ini, size);
            ImGuiIO& io = ImGui::GetIO();
            m_SavedIniFile = io.IniFilename;
            io.IniFilename = nullptr;
            ImGui::SetNextWindowFocus();
        }

        void ExitFocusMode()
        {
            m_FocusShown = false;
            ImGui::GetIO().IniFilename = m_SavedIniFile;
            m_Renderer->RunBeforeUiFrame([layout = std::move(m_FocusLayout)]
            {
                ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());
                ImGui::MarkIniSettingsDirty();
            });
        }

        bool UpdateScriptInput(const bool viewportFocused, const bool imageHovered)
        {
            const auto sim = m_Sim.Load();
            ScriptInputFrame frame;
            if (sim->Runner && !m_UiState->ExportActive)
            {
                frame.Playing = !sim->Runner->IsPaused();
                frame.ScriptsUseInput = sim->Runner->Input()->Used();
            }
            frame.ViewportFocused = viewportFocused;
            frame.TextInput = ImGui::GetIO().WantTextInput;
            frame.ViewportClicked = imageHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
            const bool captured = m_ScriptInput.Update(frame);
            m_UiState->ScriptInputCaptured.store(captured, std::memory_order_relaxed);
            return captured;
        }

        void DrawScriptInputBadge(const ImVec2 min, const ImVec2 max, const bool captured)
        {
            if (!captured && !m_ScriptInput.WaitingForClick()) return;
            const char* text = captured ? "Script input captured  -  Esc to release" : "Script input released  -  click the viewport to capture";
            const ImVec2 size = ImGui::CalcTextSize(text);
            const ImVec2 pad(12.0f, 6.0f);
            const ImVec2 origin(min.x + 12.0f + pad.x, max.y - 12.0f - pad.y - size.y);
            auto* drawList = ImGui::GetWindowDrawList();
            const ImVec4 accent = ImGui::GetStyle().Colors[ImGuiCol_CheckMark];
            drawList->AddRectFilled(ImVec2(origin.x - pad.x, origin.y - pad.y), ImVec2(origin.x + size.x + pad.x, origin.y + size.y + pad.y),
                                    ImGui::GetColorU32(ImVec4(0.08f, 0.08f, 0.08f, 0.85f)), 6.0f);
            if (captured)
            {
                drawList->AddRect(ImVec2(origin.x - pad.x, origin.y - pad.y), ImVec2(origin.x + size.x + pad.x, origin.y + size.y + pad.y),
                                  ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, 0.9f)), 6.0f, 0, 1.5f);
            }
            drawList->AddText(origin, ImGui::GetColorU32(captured ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ImVec4(0.7f, 0.7f, 0.7f, 1.0f)), text);
        }

        void DrawFlySpeedReadout(const ImVec2 min, const ImVec2 max)
        {
            constexpr float kHoldSeconds = 1.2f;
            constexpr float kFadeSeconds = 0.5f;
            const auto changedAt = m_SpeedReadoutAt.load(std::memory_order_relaxed);
            if (changedAt == 0) return;
            const auto age = std::chrono::duration<float>(std::chrono::steady_clock::now() -
                                                          std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(changedAt)))
                                 .count();
            if (age > kHoldSeconds + kFadeSeconds) return;
            const float alpha = std::clamp((kHoldSeconds + kFadeSeconds - age) / kFadeSeconds, 0.0f, 1.0f);
            const std::string text = FormatFlySpeed(m_UiState->CameraSpeedMs);
            const ImVec2 size = ImGui::CalcTextSize(text.c_str());
            const ImVec2 pad(12.0f, 6.0f);
            const ImVec2 origin((min.x + max.x - size.x) * 0.5f, max.y - size.y - pad.y * 2.0f - 24.0f);
            auto* drawList = ImGui::GetWindowDrawList();
            drawList->AddRectFilled(ImVec2(origin.x - pad.x, origin.y - pad.y), ImVec2(origin.x + size.x + pad.x, origin.y + size.y + pad.y),
                                    ImGui::GetColorU32(ImVec4(0.08f, 0.08f, 0.08f, 0.85f * alpha)), 6.0f);
            drawList->AddText(origin, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha)), text.c_str());
        }

        [[nodiscard]] bool DrawAxisGizmo(const ImVec2 viewportMin, const ImVec2 viewportMax)
        {
            constexpr float kLength = 40.0f;
            constexpr float kBubble = 11.0f;
            const float top = ViewportToolbar::Top(viewportMin.y) + ViewportToolbar::Height() + 12.0f;
            if (viewportMax.y - top < 2.0f * (kLength + kBubble) + 8.0f || viewportMax.x - viewportMin.x < 3.0f * (kLength + kBubble)) return false;
            const glm::vec2 center{viewportMax.x - ViewportToolbar::kMargin - kLength - kBubble, top + kLength + kBubble};
            const auto items = LayoutAxisGizmo(m_Camera.GetRight(), m_Camera.GetUp(), m_Camera.GetFront());
            const ImVec2 mousePos = ImGui::GetMousePos();
            const glm::vec2 mouse = glm::vec2(mousePos.x, mousePos.y) - center;
            const bool inside = glm::length(mouse) <= kLength + kBubble && ImGui::IsWindowHovered();
            const auto hit = inside ? HitAxisGizmo(items, mouse, kLength, kBubble) : std::nullopt;

            auto* drawList = ImGui::GetWindowDrawList();
            const ImVec2 origin(center.x, center.y);
            if (inside) drawList->AddCircleFilled(origin, kLength + kBubble, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.35f)), 48);
            for (const auto& item : items)
            {
                const ImVec2 position(center.x + item.Offset.x * kLength, center.y + item.Offset.y * kLength);
                const bool positive = item.Axis == ViewAxis::PosX || item.Axis == ViewAxis::PosY || item.Axis == ViewAxis::PosZ;
                const ImVec4 base = item.Axis == ViewAxis::PosX || item.Axis == ViewAxis::NegX   ? ImVec4(0.90f, 0.30f, 0.30f, 1.0f)
                                    : item.Axis == ViewAxis::PosY || item.Axis == ViewAxis::NegY ? ImVec4(0.55f, 0.80f, 0.25f, 1.0f)
                                                                                                : ImVec4(0.30f, 0.55f, 0.95f, 1.0f);
                const float shade = 0.65f + 0.35f * std::clamp(item.Depth * 0.5f + 0.5f, 0.0f, 1.0f);
                const ImU32 color = ImGui::GetColorU32(ImVec4(base.x * shade, base.y * shade, base.z * shade, positive ? 1.0f : 0.55f));
                if (positive) drawList->AddLine(origin, position, color, 2.0f);
                drawList->AddCircleFilled(position, kBubble, color, 24);
                if (hit == item.Axis) drawList->AddCircle(position, kBubble + 1.0f, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.92f)), 24, 2.0f);
                if (positive || hit == item.Axis)
                {
                    const std::string label(AxisLabel(item.Axis));
                    const ImVec2 size = ImGui::CalcTextSize(label.c_str());
                    drawList->AddText(ImVec2(position.x - size.x * 0.5f, position.y - size.y * 0.5f), ImGui::GetColorU32(ImVec4(0.08f, 0.08f, 0.08f, 1.0f)), label.c_str());
                }
            }
            if (hit)
            {
                ImGui::SetTooltip("View from %s", std::string(AxisViewName(*hit)).c_str());
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                    m_UiState->View.Push({ViewRequest::Kind::Snap, static_cast<int>(*hit)});
            }
            return inside;
        }

        [[nodiscard]] bool RenderGizmoToolbar(ImVec2 viewportMin, ImVec2 viewportMax)
        {
            struct ButtonSpec { const char* Label; GizmoOperation Op; const char* Tooltip; };
            const std::array<ButtonSpec, 3> operationButtons{{
                {"Move", GizmoOperation::Translate, "Translate (T / 1)"},
                {"Rotate", GizmoOperation::Rotate, "Rotate (R / 2)"},
                {"Scale", GizmoOperation::Scale, "Scale (S / 3)"},
            }};
            const char* modeLabel = m_UiState->ActiveGizmoMode == GizmoMode::Local ? "Local" : "World";
            const char* snapLabel = "Snap";

            const float spacing = ImGui::GetStyle().ItemSpacing.x;
            std::array<float, operationButtons.size()> opWidths{};
            float contentWidth = 0.0f;
            for (std::size_t i = 0; i < operationButtons.size(); ++i)
            {
                opWidths[i] = ViewportToolbar::TextButtonWidth(operationButtons[i].Label);
                contentWidth += opWidths[i] + spacing;
            }
            const float modeWidth = ViewportToolbar::TextButtonWidth(modeLabel);
            const float snapWidth = ViewportToolbar::TextButtonWidth(snapLabel);
            const char* rayLabel = "Ray";
            const float rayWidth = ViewportToolbar::TextButtonWidth(rayLabel);
            contentWidth += modeWidth + spacing + snapWidth + spacing + rayWidth;

            const ImVec2 panelSize(ViewportToolbar::BarWidth(contentWidth), ViewportToolbar::Height());
            const ImVec2 panelMin(std::max(viewportMax.x - panelSize.x - ViewportToolbar::kMargin, viewportMin.x + ViewportToolbar::kMargin),
                                  ViewportToolbar::Top(viewportMin.y));
            m_UiState->ViewportToolbarLeft = panelMin.x;

            if (ViewportToolbar::Begin("##GizmoToolbar", panelMin))
            {
                for (std::size_t i = 0; i < operationButtons.size(); ++i)
                {
                    const auto& button = operationButtons[i];
                    if (ViewportToolbar::Button(button.Label, opWidths[i], m_UiState->ActiveGizmoOperation == button.Op))
                        m_UiState->ActiveGizmoOperation = button.Op;
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", button.Tooltip);
                    ImGui::SameLine();
                }
                if (ViewportToolbar::Button(modeLabel, modeWidth))
                {
                    m_UiState->ActiveGizmoMode =
                        m_UiState->ActiveGizmoMode == GizmoMode::Local ? GizmoMode::World : GizmoMode::Local;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Gizmo space: local or world axes");
                ImGui::SameLine();
                if (ViewportToolbar::Button(snapLabel, snapWidth, m_UiState->GizmoSnapEnabled))
                    m_UiState->GizmoSnapEnabled = !m_UiState->GizmoSnapEnabled;
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Snap the gizmo to the configured steps");
                ImGui::SameLine();
                if (ViewportToolbar::Button(rayLabel, rayWidth, m_RayInspect)) m_RayInspect = !m_RayInspect;
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Ray inspector (I): click a pixel to trace its light ray backwards through the metric\n"
                                      "and draw it. Orbit the camera to see the path from the side. Esc clears.");
                }
            }
            ViewportToolbar::End();

            return ImGui::IsMouseHoveringRect(panelMin, ImVec2(panelMin.x + panelSize.x, panelMin.y + panelSize.y));
        }

        void UpdateGizmoAndPicking(ImVec2 min, ImVec2 max, bool imageHovered, bool toolbarHovered)
        {
            if (imageHovered && !ImGui::GetIO().WantTextInput)
            {
                if (ImGui::IsKeyChordPressed(ImGuiKey_1) || ImGui::IsKeyChordPressed(ImGuiKey_T))
                    m_UiState->ActiveGizmoOperation = GizmoOperation::Translate;
                if (ImGui::IsKeyChordPressed(ImGuiKey_2) || ImGui::IsKeyChordPressed(ImGuiKey_R))
                    m_UiState->ActiveGizmoOperation = GizmoOperation::Rotate;
                if (ImGui::IsKeyChordPressed(ImGuiKey_3) || ImGui::IsKeyChordPressed(ImGuiKey_S))
                    m_UiState->ActiveGizmoOperation = GizmoOperation::Scale;
                if (ImGui::IsKeyPressed(ImGuiKey_Escape))
                    m_UiState->SelectedEntityGuid = ViewportSelection(m_UiState->PinnedEntityGuid, m_UiState->SelectedEntityGuid, 0);
            }

            ImGuizmo::SetOrthographic(false);
            ImGuizmo::SetDrawlist();
            ImGuizmo::SetRect(min.x, min.y, max.x - min.x, max.y - min.y);

            bool gizmoActive = false;
            const auto sim = m_Sim.Load();
            if (m_UiState->SelectedEntityGuid != 0 && sim->Runner)
            {
                gizmoActive = ManipulateSelectedEntity(*sim);
            }

            if (imageHovered && !toolbarHovered && !ImGui::GetIO().WantTextInput && sim->Runner &&
                (ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_A) ||
                 (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Right, 4.0f))))
            {
                m_UiState->CreatePopup.RequestAtMouse();
            }

            if (imageHovered && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_I, false)) m_RayInspect = !m_RayInspect;
            if (imageHovered && ImGui::IsKeyPressed(ImGuiKey_Escape) && (m_RayInspect || m_Inspection.Valid))
            {
                m_RayInspect = false;
                ClearRayInspection();
            }
            if (m_RayInspect && imageHovered && !toolbarHovered && !ImGuizmo::IsOver() && sim->Runner &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                InspectRayUnderMouse(min, max, *sim);
                return;
            }
            if (imageHovered && !toolbarHovered && !gizmoActive && !ImGuizmo::IsOver() && sim->Runner &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                if (m_UiState->PinnedEntityGuid == 0)
                {
                    PickEntityUnderMouse(min, max, *sim);
                    m_BoxCandidate = true;
                    m_BoxActive = false;
                    m_BoxStart = ImGui::GetMousePos();
                }
            }
            if (m_BoxCandidate && sim->Runner) UpdateBoxSelect(min, max, *sim);

            if (imageHovered && !toolbarHovered && !gizmoActive && !ImGuizmo::IsOver() && sim->Runner &&
                !ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Right) &&
                !ImGui::IsMouseDown(ImGuiMouseButton_Middle))
            {
                DrawHoverHighlight(min, max, *sim);
            }
        }

        void UpdateBoxSelect(ImVec2 min, ImVec2 max, const SimBinding& sim)
        {
            const auto mouse = ImGui::GetMousePos();
            if (ImGui::IsKeyPressed(ImGuiKey_Escape) || !ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                const bool commit = m_BoxActive && !ImGui::IsKeyPressed(ImGuiKey_Escape);
                m_BoxCandidate = false;
                m_BoxActive = false;
                if (commit) CommitBoxSelect(min, max, sim, mouse);
                return;
            }
            if (!m_BoxActive && glm::distance(glm::vec2(m_BoxStart.x, m_BoxStart.y), glm::vec2(mouse.x, mouse.y)) < kBoxDragPx) return;
            m_BoxActive = true;
            const ImVec2 low{std::max(min.x, std::min(m_BoxStart.x, mouse.x)), std::max(min.y, std::min(m_BoxStart.y, mouse.y))};
            const ImVec2 high{std::min(max.x, std::max(m_BoxStart.x, mouse.x)), std::min(max.y, std::max(m_BoxStart.y, mouse.y))};
            auto* drawList = ImGui::GetWindowDrawList();
            const auto accent = ImGui::GetStyle().Colors[ImGuiCol_CheckMark];
            drawList->AddRectFilled(low, high, ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, 0.12f)));
            drawList->AddRect(low, high, ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, 0.9f)), 0.0f, 0, 1.5f);
        }

        void CommitBoxSelect(ImVec2 min, ImVec2 max, const SimBinding& sim, ImVec2 mouse)
        {
            const glm::vec2 viewportMin{min.x, min.y};
            const glm::vec2 viewportSize{max.x - min.x, max.y - min.y};
            if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return;
            const auto sceneLock = sim.Runner->AcquireSnapshot();
            const Scene& scene = *sceneLock;
            const RenderFrame frame = RenderFrame::ForScene(scene, m_RenderSettings->Effective().LengthUnit,
                                                            m_Camera.GetPosition());
            BoxSelectRequest request;
            request.Additive = ImGui::GetIO().KeyShift;
            request.Guids = EntitiesInScreenRect(scene, frame, viewportMin, viewportSize, m_Camera.GetViewMatrix(frame),
                                                 m_Camera.GetProjectionMatrix(), {m_BoxStart.x, m_BoxStart.y}, {mouse.x, mouse.y});
            m_UiState->PendingBoxSelect = std::move(request);
        }

        void DrawHoverHighlight(ImVec2 min, ImVec2 max, const SimBinding& sim)
        {
            const glm::vec2 viewportMin{min.x, min.y};
            const glm::vec2 viewportSize{max.x - min.x, max.y - min.y};
            if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return;

            const auto sceneLock = sim.Runner->AcquireSnapshot();
            const Scene& scene = *sceneLock;
            const RenderFrame frame = RenderFrame::ForScene(scene, m_RenderSettings->Effective().LengthUnit,
                                                            m_Camera.GetPosition());
            const auto mousePos = ImGui::GetMousePos();
            const auto view = m_Camera.GetViewMatrix(frame);
            const auto projection = m_Camera.GetProjectionMatrix();
            const auto ray = ScreenPointToRay({mousePos.x, mousePos.y}, viewportMin, viewportSize, view, projection,
                                              m_Camera.GetPosition(), frame);
            const auto hit = PickClosestEntity(scene, ray.OriginM, ray.Direction, MeshRadiusOverride());
            if (!hit) return;
            const auto& metadata = scene.Registry().get<MetadataComponent>(hit->Entity);
            if (metadata.Guid == m_UiState->SelectedEntityGuid) return;

            const auto& transform = scene.Registry().get<TransformComponent>(hit->Entity);
            const auto center = frame.ToRender(transform.Position);
            const auto screen = RenderPointToScreen(center, viewportMin, viewportSize, view, projection);
            if (!screen) return;
            const float renderRadius = frame.ToRenderLength(BoundingRadiusOf(scene, hit->Entity, MeshRadiusOverride()));
            const auto edge = RenderPointToScreen(center + m_Camera.GetRight() * renderRadius, viewportMin, viewportSize, view,
                                                  projection);
            const float radius = std::clamp(edge ? glm::distance(*screen, *edge) : 12.0f, 8.0f, 4000.0f);

            const ImU32 color = ImGui::GetColorU32(ImGuiCol_CheckMark);
            auto* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRect(min, max, true);
            drawList->AddCircle({screen->x, screen->y}, radius, color, 64, 2.0f);
            const ImVec2 label{mousePos.x + 14.0f, mousePos.y + 16.0f};
            const auto size = ImGui::CalcTextSize(metadata.Name.c_str());
            drawList->AddRectFilled({label.x - 4.0f, label.y - 2.0f}, {label.x + size.x + 4.0f, label.y + size.y + 2.0f},
                                    ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.67f)), 3.0f);
            drawList->AddText(label, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.92f)), metadata.Name.c_str());
            drawList->PopClipRect();
        }

        bool ManipulateSelectedEntity(const SimBinding& sim)
        {
            glm::mat4 model(1.0f);
            bool hasTransform = false;
            bool editable = true;
            RenderFrame frame;
            std::string entityName;
            {
                const auto sceneLock = sim.Runner->AcquireSnapshot();
                const Scene& scene = *sceneLock;
                frame = RenderFrame::ForScene(scene, m_RenderSettings->Effective().LengthUnit,
                                              m_Camera.GetPosition());
                const auto entity = scene.FindByGuid(m_UiState->SelectedEntityGuid);
                if (scene.IsValid(entity) && scene.Registry().all_of<TransformComponent>(entity))
                {
                    if (const auto* metadata = scene.Registry().try_get<MetadataComponent>(entity)) entityName = metadata->Name;
                    // Gizmo matrix: render-space translation and rotation, the entity's own Scale (dimensionless).
                    const auto& transform = scene.Registry().get<TransformComponent>(entity);
                    model = transform.GetRenderMatrix(frame.OriginM, frame.LengthUnitM, frame.LengthUnitM);
                    hasTransform = true;
                    editable = !IsHidden(scene, entity) && !IsLocked(scene, entity);
                }
            }
            if (!hasTransform)
            {
                m_UiState->SelectedEntityGuid = 0;
                return false;
            }
            if (!editable) return false;

            const glm::mat4 view = m_Camera.GetViewMatrix(frame);
            glm::mat4 projection = m_Camera.GetProjectionMatrix();
            projection[1][1] *= -1.0f;
            const auto operation = ToImGuizmoOperation(m_UiState->ActiveGizmoOperation);
            const auto mode = m_UiState->ActiveGizmoMode == GizmoMode::Local ? ImGuizmo::LOCAL : ImGuizmo::WORLD;

            float snapValues[3]{};
            const float* snapPtr = nullptr;
            if (m_UiState->GizmoSnapEnabled)
            {
                switch (m_UiState->ActiveGizmoOperation)
                {
                case GizmoOperation::Translate:
                    // Boundary SI -> render space: the gizmo works in render units.
                    snapValues[0] = static_cast<float>(m_UiState->GizmoTranslateSnapM.x / frame.LengthUnitM);
                    snapValues[1] = static_cast<float>(m_UiState->GizmoTranslateSnapM.y / frame.LengthUnitM);
                    snapValues[2] = static_cast<float>(m_UiState->GizmoTranslateSnapM.z / frame.LengthUnitM);
                    break;
                case GizmoOperation::Rotate:
                    snapValues[0] = snapValues[1] = snapValues[2] = m_UiState->GizmoRotateSnapDegrees;
                    break;
                case GizmoOperation::Scale:
                    snapValues[0] = snapValues[1] = snapValues[2] = m_UiState->GizmoScaleSnap;
                    break;
                }
                snapPtr = snapValues;
            }

            const glm::mat4 before = model;
            const bool manipulated = ImGuizmo::Manipulate(glm::value_ptr(view), glm::value_ptr(projection),
                                                           operation, mode, glm::value_ptr(model), nullptr, snapPtr);
            if (manipulated && GizmoMatrixChanged(before, model))
            {
                float t[3], r[3], s[3];
                ImGuizmo::DecomposeMatrixToComponents(glm::value_ptr(model), t, r, s);
                const glm::dvec3 position = frame.ToWorld(glm::vec3(t[0], t[1], t[2]));
                const glm::vec3 scale(s[0], s[1], s[2]);
                const auto guid = m_UiState->SelectedEntityGuid;
                CommandOptions options;
                options.Undoable = sim.Runner->IsPaused();
                const char* verb = m_UiState->ActiveGizmoOperation == GizmoOperation::Translate ? "Move"
                                   : m_UiState->ActiveGizmoOperation == GizmoOperation::Rotate  ? "Rotate"
                                                                                                : "Scale";
                options.Label = entityName.empty() ? std::string(verb) : std::format("{} {}", verb, ShortenLabel(entityName, 28));
                options.CoalesceKey = std::format("gizmo:{}:{}", guid, verb);
                sim.Runner->EnqueueCommands(
                    {SetFieldCommand{guid, "Transform", "Position", position},
                     SetFieldCommand{guid, "Transform", "Rotation", glm::vec3(r[0], r[1], r[2])},
                     SetFieldCommand{guid, "Transform", "Scale", scale}},
                    std::move(options));
            }

            return ImGuizmo::IsOver() || ImGuizmo::IsUsing();
        }

        void ClearRayInspection()
        {
            m_Inspection = {};
            m_RayLines.reset();
        }

        void InspectRayUnderMouse(const ImVec2 min, const ImVec2 max, const SimBinding& sim)
        {
            const glm::vec2 size{max.x - min.x, max.y - min.y};
            if (size.x <= 0.0f || size.y <= 0.0f) return;
            const ImVec2 mouse = ImGui::GetMousePos();
            m_InspectedPixel = {(mouse.x - min.x) / size.x, (mouse.y - min.y) / size.y};
            const glm::dvec2 ndc{2.0 * m_InspectedPixel.x - 1.0, 1.0 - 2.0 * m_InspectedPixel.y};
            const auto direction = CameraPixelDirection(m_Camera, static_cast<double>(size.x / size.y), ndc);
            const auto sceneLock = sim.Runner->AcquireSnapshot();
            m_Inspection = InspectRay(*sceneLock, m_Camera.GetPosition(), direction, m_RenderSettings->Effective(), m_ObserverGuid);
            m_InspectedFrom = m_Camera.GetPosition();
            m_RayLines = std::make_shared<const std::vector<OverlaySegment>>(RayInspectionOverlay(m_Inspection));
        }

        // The clicked pixel (while the camera has not moved) and a panel with what the ray did. Returns whether the mouse
        // is over the panel.
        bool DrawRayInspection(const ImVec2 min, const ImVec2 max)
        {
            if (!m_Inspection.Valid && !m_RayInspect) return false;
            auto* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRect(min, max, true);
            const ImU32 accent = ImGui::GetColorU32(ImVec4(1.0f, 0.85f, 0.3f, 1.0f));
            if (m_Inspection.Valid && m_InspectedFrom == m_Camera.GetPosition())
            {
                const ImVec2 at(min.x + m_InspectedPixel.x * (max.x - min.x), min.y + m_InspectedPixel.y * (max.y - min.y));
                drawList->AddCircle(at, 7.0f, accent, 24, 2.0f);
                drawList->AddLine(ImVec2(at.x - 12.0f, at.y), ImVec2(at.x - 4.0f, at.y), accent, 1.5f);
                drawList->AddLine(ImVec2(at.x + 4.0f, at.y), ImVec2(at.x + 12.0f, at.y), accent, 1.5f);
                drawList->AddLine(ImVec2(at.x, at.y - 12.0f), ImVec2(at.x, at.y - 4.0f), accent, 1.5f);
                drawList->AddLine(ImVec2(at.x, at.y + 4.0f), ImVec2(at.x, at.y + 12.0f), accent, 1.5f);
            }
            drawList->PopClipRect();

            std::vector<std::string> lines;
            if (!m_Inspection.Valid)
            {
                lines.emplace_back("Ray inspector: click a pixel");
            }
            else
            {
                const auto& ray = m_Inspection;
                std::string fate(RayFateName(ray.Fate));
                if (ray.Fate == RayFate::Object && !ray.ObjectName.empty()) fate += ": " + ray.ObjectName;
                lines.push_back(std::format("Ray {}", fate));
                if (ray.Curved && std::isfinite(ray.ImpactParameterGeo))
                {
                    lines.push_back(std::format("Impact parameter b = {:.3f} M   Carter Q = {:.3f} M^2", ray.ImpactParameterGeo, ray.CarterGeo2));
                    lines.push_back(std::format("Closest approach r = {:.3f} M  (horizon {:.3f}, photon orbits {:.3f} / {:.3f})",
                                                ray.ClosestRadiusGeo, ray.HorizonGeo, ray.PhotonOrbitProgradeGeo,
                                                ray.PhotonOrbitRetrogradeGeo));
                    lines.push_back(std::format("Windings {:.2f}   Equator crossings {}   Steps {}", ray.Windings,
                                                ray.EquatorCrossings, ray.Steps));
                }
                if (ray.Fate == RayFate::Sky) lines.push_back(std::format("Bent by {:.2f} deg", ray.DeflectionDeg));
                for (const auto& crossing : ray.DiskCrossings)
                {
                    lines.push_back(std::format("Disk at r = {:.2f} M (order {}): g = {:.3f}  (gravity {:.3f} x Doppler {:.3f})",
                                                crossing.RadiusGeo, crossing.Order, crossing.G, crossing.GGravity,
                                                crossing.G / crossing.GGravity));
                }
                for (const auto& note : ray.Notes) lines.push_back(note);
                lines.emplace_back(m_RayInspect ? "Click another pixel, Esc to stop" : "Esc clears");
            }

            const ImVec2 pad(10.0f, 6.0f);
            const float lineHeight = ImGui::GetTextLineHeightWithSpacing();
            float width = 0.0f;
            for (const auto& line : lines) width = std::max(width, ImGui::CalcTextSize(line.c_str()).x);
            const ImVec2 size(width + 2.0f * pad.x, static_cast<float>(lines.size()) * lineHeight + 2.0f * pad.y);
            const ImVec2 origin(min.x + 12.0f, max.y - 12.0f - size.y - 40.0f);
            drawList->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), ImGui::GetColorU32(ImVec4(0.06f, 0.06f, 0.06f, 0.85f)), 6.0f);
            drawList->AddRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), accent, 6.0f, 0, 1.0f);
            float y = origin.y + pad.y;
            for (std::size_t i = 0; i < lines.size(); ++i, y += lineHeight)
            {
                const bool last = i + 1 == lines.size() && m_Inspection.Valid;
                drawList->AddText(ImVec2(origin.x + pad.x, y),
                                  ImGui::GetColorU32(i == 0 ? ImVec4(1.0f, 0.9f, 0.5f, 1.0f)
                                                     : last ? ImVec4(0.6f, 0.6f, 0.6f, 1.0f)
                                                            : ImVec4(0.92f, 0.92f, 0.92f, 1.0f)),
                                  lines[i].c_str());
            }
            return ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + size.x, origin.y + size.y));
        }

        // The A/B divider: labels for both sides and a handle to drag. Returns whether the mouse is on it.
        bool DrawCompareDivider(const ImVec2 min, const ImVec2 max, const bool imageHovered)
        {
            const auto& settings = m_RenderSettings->Effective();
            if (!settings.Comparing())
            {
                m_SplitDragging = false;
                return false;
            }
            const float width = max.x - min.x;
            const float x = min.x + std::clamp(settings.CompareSplit, 0.0f, 1.0f) * width;
            const ImVec2 mouse = ImGui::GetMousePos();
            const bool near = imageHovered && std::abs(mouse.x - x) <= 6.0f && mouse.y >= min.y && mouse.y <= max.y;
            if (near && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) m_SplitDragging = true;
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) m_SplitDragging = false;
            if (m_SplitDragging)
            {
                const float split = std::clamp((mouse.x - min.x) / std::max(width, 1.0f), 0.0f, 1.0f);
                if (std::abs(split - settings.CompareSplit) > 0.5f / std::max(width, 1.0f))
                    m_RenderSettings->PostOverride("compare.split", std::format("{}", split));
            }
            if (near || m_SplitDragging) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

            auto* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRect(min, max, true);
            const float handleY = 0.5f * (min.y + max.y);
            const ImU32 white = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, near || m_SplitDragging ? 1.0f : 0.8f));
            drawList->AddCircleFilled(ImVec2(x, handleY), 9.0f, ImGui::GetColorU32(ImVec4(0.1f, 0.1f, 0.1f, 0.85f)), 24);
            drawList->AddCircle(ImVec2(x, handleY), 9.0f, white, 24, 2.0f);
            drawList->AddTriangleFilled(ImVec2(x - 6.0f, handleY), ImVec2(x - 2.0f, handleY - 4.0f), ImVec2(x - 2.0f, handleY + 4.0f), white);
            drawList->AddTriangleFilled(ImVec2(x + 6.0f, handleY), ImVec2(x + 2.0f, handleY - 4.0f), ImVec2(x + 2.0f, handleY + 4.0f), white);

            const auto label = [&](const ImVec2 at, const std::string& text, const bool right)
            {
                const ImVec2 size = ImGui::CalcTextSize(text.c_str());
                const ImVec2 pos(right ? at.x + 8.0f : at.x - 8.0f - size.x, at.y);
                drawList->AddRectFilled(ImVec2(pos.x - 5.0f, pos.y - 3.0f), ImVec2(pos.x + size.x + 5.0f, pos.y + size.y + 3.0f),
                                        ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.65f)), 4.0f);
                drawList->AddText(pos, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.95f)), text.c_str());
            };
            const float labelY = max.y - ImGui::GetTextLineHeight() - 14.0f;
            label(ImVec2(x, labelY), std::format("A: {}", m_RenderSettings->ProfileFor(m_RenderSettings->ActiveContext()).Name), false);
            label(ImVec2(x, labelY), std::format("B: {}", ResolveCompareSettings(settings, m_RenderSettings->Profiles()).Label), true);
            drawList->PopClipRect();
            return near || m_SplitDragging;
        }

        // Names (and GPU time) of what a pipeline stage view shows
        void DrawStageLabels(const ImVec2 min, const ImVec2 max)
        {
            const auto stage = m_RenderSettings->Effective().Stage;
            if (stage == StageView::Final) return;
            const auto stats = m_Renderer->GetBufferTargetStats(kViewportBufferId);
            const auto scopeMs = [&](const MosaicTile& tile) -> std::optional<double>
            {
                if (!stats) return std::nullopt;
                double total = 0.0;
                bool any = false;
                for (const auto scope : tile.Scopes)
                {
                    if (scope.empty()) continue;
                    for (const auto& pass : stats->Passes)
                    {
                        if (pass.Name != scope) continue;
                        total += pass.Ms;
                        any = true;
                    }
                }
                if (!any) return std::nullopt;
                return total;
            };
            auto* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRect(min, max, true);
            const auto label = [&](const ImVec2 at, const MosaicTile& tile)
            {
                const auto ms = scopeMs(tile);
                const std::string text = ms ? std::format("{}  {:.2f} ms", tile.Label, *ms) : std::string(tile.Label);
                const ImVec2 size = ImGui::CalcTextSize(text.c_str());
                drawList->AddRectFilled(ImVec2(at.x - 4.0f, at.y - 2.0f), ImVec2(at.x + size.x + 4.0f, at.y + size.y + 2.0f),
                                        ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.65f)), 3.0f);
                drawList->AddText(at, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.95f)), text.c_str());
            };
            const float top = ViewportToolbar::Top(min.y) + ViewportToolbar::Height() + 8.0f;
            if (stage == StageView::Mosaic)
            {
                const float tileW = (max.x - min.x) / static_cast<float>(kMosaicColumns);
                const float tileH = (max.y - min.y) / static_cast<float>(kMosaicRows);
                for (std::size_t i = 0; i < kMosaicTiles.size(); ++i)
                {
                    const auto column = static_cast<float>(i % kMosaicColumns);
                    const auto row = static_cast<float>(i / kMosaicColumns);
                    const float y = row == 0.0f ? top : min.y + row * tileH + 8.0f;
                    label(ImVec2(min.x + column * tileW + 10.0f, y), kMosaicTiles[i]);
                }
            }
            else if (const auto it = std::ranges::find(kMosaicTiles, stage, &MosaicTile::Stage); it != kMosaicTiles.end())
            {
                label(ImVec2(min.x + 10.0f, top), *it);
            }
            drawList->PopClipRect();
        }

        void PickEntityUnderMouse(ImVec2 min, ImVec2 max, const SimBinding& sim)
        {
            const glm::vec2 viewportMin{min.x, min.y};
            const glm::vec2 viewportSize{max.x - min.x, max.y - min.y};
            if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return;

            const auto sceneLock = sim.Runner->AcquireSnapshot();
            const Scene& scene = *sceneLock;
            const RenderFrame frame = RenderFrame::ForScene(scene, m_RenderSettings->Effective().LengthUnit,
                                                            m_Camera.GetPosition());
            const auto mousePos = ImGui::GetMousePos();
            const auto ray = ScreenPointToRay({mousePos.x, mousePos.y}, viewportMin, viewportSize,
                                              m_Camera.GetViewMatrix(frame), m_Camera.GetProjectionMatrix(),
                                              m_Camera.GetPosition(), frame);
            const auto hits = PickAllEntities(scene, ray.OriginM, ray.Direction, MeshRadiusOverride());
            const bool repeat = m_LastPickValid && glm::distance(m_LastPickMouse, glm::vec2(mousePos.x, mousePos.y)) <= kPickRepeatPx;
            m_LastPickMouse = {mousePos.x, mousePos.y};
            m_LastPickValid = true;
            const auto current = repeat ? scene.FindByGuid(m_UiState->SelectedEntityGuid) : entt::entity{entt::null};
            if (const auto hit = CyclePick(hits, current))
            {
                m_UiState->SelectedEntityGuid = scene.Registry().get<MetadataComponent>(hit->Entity).Guid;
            }
            else
            {
                m_UiState->SelectedEntityGuid = 0;
            }
        }

        [[nodiscard]] BoundingRadiusOverride MeshRadiusOverride() const
        {
            return [this](const Scene& s, entt::entity entity) -> std::optional<double>
            {
                const auto* mesh = s.Registry().try_get<const MeshComponent>(entity);
                if (!mesh || mesh->AssetPath.empty()) return std::nullopt;
                const double localRadius = static_cast<double>(m_Meshes->BoundingRadius(mesh->AssetPath)) * mesh->MetresPerUnit;
                if (const auto* transform = s.Registry().try_get<const TransformComponent>(entity))
                {
                    return localRadius * static_cast<double>(std::max({transform->Scale.x, transform->Scale.y, transform->Scale.z}));
                }
                return localRadius;
            };
        }

        void FixupPendingConvexHulls()
        {
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return;
            std::vector<std::pair<std::uint64_t, std::string>> pending;
            {
                const auto sceneLock = sim->Runner->AcquireSnapshot();
                for (auto [entity, mesh, collider, metadata] :
                     sceneLock->Registry()
                         .view<const MeshComponent, const ColliderComponent, const MetadataComponent>()
                         .each())
                {
                    if (collider.Shape == ColliderShape::ConvexMesh && collider.ConvexHullPoints.empty()
                        && !mesh.AssetPath.empty())
                    {
                        pending.emplace_back(metadata.Guid, mesh.AssetPath);
                    }
                }
            }
            for (const auto& [guid, assetPath] : pending)
            {
                const auto gltfScene = m_Meshes->GetOrLoad(assetPath);
                if (!gltfScene || gltfScene->Geometry.Vertices.empty()) continue;
                auto points = gltfScene->Geometry.Vertices;
                sim->Runner->EnqueueSystemEdit([guid, points = std::move(points)](Scene& scene)
                {
                    const auto entity = scene.FindByGuid(guid);
                    if (scene.IsValid(entity) && scene.Registry().all_of<ColliderComponent>(entity))
                    {
                        scene.Registry().get<ColliderComponent>(entity).ConvexHullPoints = points;
                    }
                });
            }
        }

        [[nodiscard]] std::string StartupScenePath() const
        {
            return ResolveStartupScene(m_UiState->StartupScenePath, m_AppState->GetLastScenePath());
        }

        bool BeginSceneLoad(std::string path, const SceneLoader::Result::Kind kind)
        {
            return m_Loader.Begin(std::move(path), kind);
        }

        void CreateDefaultScene(const std::string& name, const std::string& entityName)
        {
            PopulateDefaultScene(m_Scenes->CreateScene(name), entityName);
        }

        void PollSceneLoad()
        {
            const auto result = m_Loader.Poll();
            if (!result) return;

            using Kind = SceneLoader::Result::Kind;
            const auto recovered = result->Ok && result->LoadKind == Kind::Startup && m_UiState->RecoveredFrom
                                           && m_UiState->RecoveredFrom->File == result->Path
                                       ? m_UiState->RecoveredFrom
                                       : std::nullopt;
            if (result->Ok)
            {
                CommitCamera();
                if (result->LoadKind == Kind::Template)
                {
                    m_UiState->CurrentScenePath.clear();
                }
                else if (recovered)
                {
                    m_UiState->CurrentScenePath = recovered->ScenePath;
                }
                else
                {
                    m_UiState->CurrentScenePath = result->Path;
                    m_AppState->NotifySceneOpened(result->Path);
                }
                if (result->LoadKind == Kind::Startup)
                {
                    m_Logger->Info("ViewportLayer: loaded scene '{}'", result->SceneName);
                }
                m_Logger->Notifications()->Post(
                    NotificationKind::Success, "Scene loaded",
                    std::format("{} ({} mesh{}, {:.1f} s)", result->SceneName, result->MeshCount,
                                result->MeshCount == 1 ? "" : "es", result->Seconds),
                    0.0f, "scene-load");
                if (!result->FailedMeshes.empty())
                {
                    m_Logger->Notifications()->Post(
                        NotificationKind::Warning, "Meshes failed to load",
                        std::format("{} of {} in {}, first: {}", result->FailedMeshes.size(), result->MeshCount,
                                    result->SceneName, result->FailedMeshes.front()),
                        0.0f, "scene-meshes");
                }
                if (result->WarningCount > 0)
                {
                    m_Logger->Notifications()->Post(
                        NotificationKind::Warning, "Scene warnings",
                        std::format("{} warning{} in {}, see log", result->WarningCount,
                                    result->WarningCount == 1 ? "" : "s", result->SceneName),
                        0.0f, "scene-warnings");
                }
                m_RenderSettings->LoadScene(result->RenderExtension, m_UiState->CurrentScenePath);
                m_EditorViewPinned = false;
                m_FrameOnLoad = false;
                if (const auto cached = m_AppState->LookupSceneCamera(m_UiState->CurrentScenePath))
                {
                    m_UiState->CameraPositionM = cached->PositionM;
                    m_UiState->CameraYaw = cached->Yaw;
                    m_UiState->CameraPitch = cached->Pitch;
                    if (cached->SpeedMs > 0.0) m_UiState->CameraSpeedMs = cached->SpeedMs;
                }
                else if (const auto& view = result->Editor)
                {
                    m_EditorViewPinned = true;
                    m_UiState->CameraPositionM = view->PositionM;
                    m_UiState->CameraYaw = view->Yaw;
                    m_UiState->CameraPitch = view->Pitch;
                    m_UiState->CameraFov = view->Fov;
                    if (view->SpeedMs) m_UiState->CameraSpeedMs = *view->SpeedMs;
                }
                else m_FrameOnLoad = !m_UiState->ExitWhenExportDone;
                m_TrackedPose = CurrentCameraPose();
                ResetBookmarks(result->Bookmarks);
                for (const auto& warning : m_RenderSettings->Warnings())
                {
                    m_Logger->Warn("ViewportLayer: {}", warning);
                    m_Logger->Notifications()->Post(NotificationKind::Warning, "Render settings", warning, 0.0f,
                                                    "render-warning");
                }
                StartSimulationFor(result->SceneName);
                if (recovered) AdoptRecovery(*recovered);
            }
            else if (result->LoadKind == Kind::Startup)
            {
                m_Logger->Warn("ViewportLayer: failed to load '{}' ({}), creating a default scene", result->Path,
                               result->Error);
                m_Logger->Notifications()->Post(NotificationKind::Warning, "Scene failed to load",
                                                std::format("{}: {}\nStarted with a default scene", result->Path, result->Error),
                                                0.0f, "scene-load");
                CreateDefaultScene("ViewportDefault", "BlackHole");
                ResetBookmarks({});
                m_UiState->CurrentScenePath.clear();
                m_RenderSettings->LoadScene({});
                StartSimulationFor("ViewportDefault");
            }
            else
            {
                m_Logger->Error("ViewportLayer: failed to load scene '{}': {}", result->Path, result->Error);
                m_Logger->Notifications()->Post(NotificationKind::Error, "Scene failed to load",
                                                std::format("{}: {}", result->Path, result->Error), 0.0f, "scene-load");
            }
        }

        void AdoptRecovery(const RecoveredScene& recovered)
        {
            m_UiState->SceneState.MarkSaved(m_UiState->SceneState.LiveRevision(), false);
            if (const auto adopted = m_UiState->Recovery.Adopt(recovered.File); !adopted)
                m_Logger->Warn("ViewportLayer: could not adopt recovery copy: {}", adopted.error());
            m_Logger->Notifications()->Post(NotificationKind::Info, "Unsaved changes restored",
                                            recovered.ScenePath.empty() ? recovered.SceneName : recovered.ScenePath,
                                            0.0f, "scene-recovery");
        }

        void ReportInitErrors(SimulationRunner& runner)
        {
            for (const auto& error : runner.TakeInitErrors())
            {
                m_Logger->Notifications()->Post(NotificationKind::Error, "Simulation failed to start",
                                                std::format("{}: {}", m_UiState->CurrentSceneName, error), 0.0f,
                                                "sim-init");
            }
        }

        void SyncInputMap(const Scene& scene, const std::uint64_t sceneId)
        {
            auto& settings = ScriptInputSettings::Instance();
            SignatureHasher key;
            key.Value(sceneId);
            key.Value(scene.ExtensionRevision());
            key.Value(settings.Revision());
            if (key.Digest() == std::exchange(m_InputMapKey, key.Digest())) return;
            std::string problem;
            m_ScriptInput.SetMap(EffectiveActionMap(&scene, settings.User(), &problem));
            if (!problem.empty())
            {
                m_Logger->Notifications()->Post(NotificationKind::Warning, "Scene input bindings ignored", problem, 0.0f, "script-input");
            }
        }

        void StartSimulationFor(const std::string& sceneName)
        {
            if (const auto previous = m_Sim.Load(); previous->Runner && !m_UiState->CurrentSceneName.empty())
            {
                // Joined on a worker: the old simulation may be in the middle of a long tick.
                m_Scenes->DestroySimulationAsync(m_UiState->CurrentSceneName);
            }

            auto modules = MakeAppSimulationModules(
                m_Dispatcher, m_Logger, *m_Assets,
                RenderBridge{
                    .Set = [settings = m_RenderSettings](const std::string& key, const std::string& value)
                    {
                        auto error = RenderSettingsService::ValidateSetting(key, value);
                        if (error.empty()) settings->PostOverride(key, value);
                        return error;
                    },
                    .Get = [settings = m_RenderSettings](const std::string& key) { return settings->ReadSetting(key); }},
                [logger = m_Logger](std::string message) { logger->Info("[AnimationGraph] {}", message); }, m_UiState->GraphTrace);
            modules.Gravity->SetGravityMultiplier(m_UiState->GravityMultiplier);
            SimulationOptions options;
            options.FixedTimestep = std::chrono::duration<float>(1.0f / std::max(m_UiState->SimulationTickRate, 1.0f));
            options.UseFixedTimestep = m_UiState->SimulationFixedTimestep;
            auto runner = m_Scenes->CreateSimulation(sceneName, modules.All(), options);
            modules.Attach(*runner);
            m_ScriptInput.SetTarget(runner->Input());
            m_InputMapKey = 0;
            runner->Start();
            runner->SetPaused(true);
            m_Sim.Publish(SimBinding{runner});
            m_UiState->SceneState.Reset(runner->AcquireSnapshot().ContentRevision());
            m_UiState->CurrentSceneName = sceneName;
            m_UiState->SelectedEntityGuid = 0;
            m_Pipeline.ClearObjectPaths();
        }

        void CheckPendingSceneSwitch()
        {
            if (m_UiState->PendingNewScene.exchange(false))
            {
                const auto name = "Untitled-" + std::to_string(++m_SceneCounter);
                CommitCamera();
                CreateDefaultScene(name, "Black Hole");
                ResetBookmarks({});
                m_UiState->CurrentScenePath.clear();
                m_RenderSettings->LoadScene({});
                StartSimulationFor(name);
            }
            else if (auto path = m_UiState->PendingLoadScenePath.Take())
            {
                if (!BeginSceneLoad(*path, SceneLoader::Result::Kind::File))
                    m_UiState->PendingLoadScenePath.Restore(std::move(*path));
            }
            else if (auto path = m_UiState->PendingLoadTemplatePath.Take())
            {
                if (!BeginSceneLoad(*path, SceneLoader::Result::Kind::Template))
                    m_UiState->PendingLoadTemplatePath.Restore(std::move(*path));
            }

            const auto sim = m_Sim.Load();
            if (m_UiState->PendingSnapshotForPlay.exchange(false) && sim->Runner)
            {
                if (sim->Play->Resume(sim->Runner)) m_Pipeline.ClearObjectPaths();
            }
            for (const auto& request : m_UiState->Transport.Take())
            {
                if (sim->Runner) ApplyTransportRequest(*sim, request);
            }
            m_UiState->PlaySessionActive = sim->Runner && sim->Play->Active();

            if (m_UiState->PendingStopSimulation.exchange(false) && sim->Runner)
            {
                m_RenderSettings->ClearRuntimeOverrides();
                // Render settings edited while playing are kept; everything else returns to the pre-play scene
                sim->Play->Stop(sim->Runner, m_RenderSettings->PersistsToScene()
                                                 ? std::optional(m_RenderSettings->SceneYaml())
                                                 : std::nullopt);
            }
            m_UiState->Bookmarks.Set(sim->Runner ? sim->Play->Bookmarks() : std::vector<BookmarkInfo>{});
        }

        void ApplyTransportRequest(const SimBinding& sim, const TransportRequest& request)
        {
            switch (request.What)
            {
            case TransportRequest::Kind::Step:
                if (!sim.Runner->IsPaused()) break;
                if (!sim.Play->Active() && sim.Play->Resume(sim.Runner, false)) m_Pipeline.ClearObjectPaths();
                sim.Runner->Step(request.Ticks);
                break;
            case TransportRequest::Kind::Snapshot:
                if (!sim.Play->Active() && sim.Play->Resume(sim.Runner, false)) m_Pipeline.ClearObjectPaths();
                sim.Play->Capture(sim.Runner);
                break;
            case TransportRequest::Kind::Restore: sim.Play->Restore(sim.Runner, request.Index); break;
            }
        }

        // Lowers the tracer resolution while the frame time is over the profile's budget; interactive contexts only
        void UpdateGovernor(const RenderContext context)
        {
            const auto& settings = m_RenderSettings->Effective();
            const bool active = settings.FrameGovernor && (context == RenderContext::Edit || context == RenderContext::Play);
            if (m_LastStep.Rung > 0) m_Governor.Hold(std::chrono::steady_clock::now() + std::chrono::milliseconds(700));
            const auto stats = active ? m_Renderer->GetBufferTargetStats(kViewportBufferId) : std::nullopt;
            const float previous = m_UiState->RenderGovernorScale;
            m_UiState->RenderGovernorScale = m_Governor.Update(active && stats && stats->Visible,
                                                               stats ? stats->AverageFrameMs : 0.0, settings.FrameBudgetMs);
            if (m_UiState->RenderGovernorScale != previous)
                m_Logger->Trace("Governor: {:.0f}% -> {:.0f}% (frame {:.1f} ms, budget {:.1f} ms)", previous * 100.0f,
                                m_UiState->RenderGovernorScale * 100.0f, stats ? stats->AverageFrameMs : 0.0, settings.FrameBudgetMs);
        }

        LadderStep StepRefinement(const RenderSettings& settings, const std::uint64_t sceneKey)
        {
            const auto now = std::chrono::steady_clock::now();
            SignatureHasher still;
            still.Value(m_Camera.GetPosition());
            still.Value(m_Camera.GetFront());
            still.Value(m_Camera.GetUp());
            still.Value(m_Camera.GetFov());
            still.Pointer(m_RenderSettings->Snapshot().get());
            still.Value(m_ObserverGuid);
            still.Value(sceneKey);
            still.Value(m_ActiveContext);
            if (still.Digest() != std::exchange(m_StillHash, still.Digest())) m_StillSince = now;

            const bool enabled = settings.FrameGovernor && m_ActiveContext == RenderContext::Edit;
            std::uint64_t frames = 0;
            if (enabled)
            {
                if (const auto stats = m_Renderer->GetBufferTargetStats(kViewportBufferId)) frames = stats->FramesRendered;
            }
            m_LastStep = m_Ladder.Next({.Enabled = enabled, .InteractiveScale = m_UiState->RenderGovernorScale,
                                        .StillMs = std::chrono::duration<double, std::milli>(now - m_StillSince).count(),
                                        .FramesDone = frames});
            return m_LastStep;
        }

        void LogRefinement(const LadderStep& step)
        {
            auto status = m_Pipeline.Refinement();
            status.Idle = status.Idle && status.Samples > 0;
            const bool checkpoint = status.Samples != m_LoggedSamples && (status.Samples % 16 == 0 || status.Samples == status.MaxSamples);
            if (step.Rung == m_LoggedRung && step.Scale == m_LoggedScale && status.Idle == m_LoggedIdle && !checkpoint) return;
            m_LoggedRung = step.Rung;
            m_LoggedScale = step.Scale;
            m_LoggedIdle = status.Idle;
            m_LoggedSamples = status.Samples;
            m_Logger->Trace("Refinement: rung {} scale {:.0f}% samples {}/{}{}", step.Rung, step.Scale * 100.0f, status.Samples,
                            status.MaxSamples, status.Idle ? " idle" : "");
        }

        void RequestFrameOnChange(const std::uint64_t sceneKey, const bool interactive, const LadderStep& step)
        {
            SignatureHasher inputs;
            inputs.Value(m_Camera.GetPosition());
            inputs.Value(m_Camera.GetFront());
            inputs.Value(m_Camera.GetUp());
            inputs.Value(m_Camera.GetFov());
            inputs.Pointer(m_RenderSettings->Snapshot().get());
            inputs.Value(step.Scale);
            inputs.Value(step.Accumulate);
            inputs.Value(m_ObserverGuid);
            inputs.Value(sceneKey);
            inputs.Value(interactive);
            inputs.Pointer(m_RayLines.get());
            if (inputs.Digest() == std::exchange(m_LastInputs, inputs.Digest())) return;
            m_Renderer->RequestViewportFrame();
        }

        // The profile for what the viewport is doing, scripts' overrides, and the mirror of edits into the scene
        void UpdateRenderSettings()
        {
            const auto sim = m_Sim.Load();
            auto context = RenderContext::Edit;
            if (m_UiState->ExportActive) context = RenderContext::Export;
            else if (m_UiState->ReferenceView) context = RenderContext::Reference;
            else if (sim->Runner && !sim->Runner->IsPaused()) context = RenderContext::Play;
            m_ActiveContext = context;
            m_RenderSettings->SetActiveContext(context);
            UpdateGovernor(context);

            std::vector<std::string> errors;
            m_RenderSettings->DrainPosted(&errors);
            for (const auto& error : errors) m_Logger->Warn("render.set: {}", error);

            using namespace std::chrono_literals;
            const auto now = std::chrono::steady_clock::now();
            if (sim->Runner && m_RenderSettings->SceneWritePending() && now - m_LastRenderWrite >= 200ms)
            {
                if (auto text = m_RenderSettings->TakeSceneWrite())
                {
                    sim->Runner->EnqueueEdit([text = std::move(*text)](Scene& scene) { StoreRenderExtension(scene, text); });
                    m_LastRenderWrite = now;
                }
            }
        }

        [[nodiscard]] SceneCameraPose CurrentCameraPose() const
        {
            return {m_UiState->CameraPositionM, m_UiState->CameraYaw, m_UiState->CameraPitch, m_UiState->CameraSpeedMs};
        }

        void CommitCamera()
        {
            if (!m_CameraPending) return;
            m_CameraPending = false;
            if (m_UiState->CurrentScenePath.empty()) return;
            m_AppState->StoreSceneCamera(m_UiState->CurrentScenePath, CurrentCameraPose());
            m_AppState->FlushSceneCameras();
        }

        void TrackCamera()
        {
            if (m_UiState->IntroActive || m_UiState->ExportActive || m_UiState->SceneCameraActive) return;
            const auto pose = CurrentCameraPose();
            const auto now = std::chrono::steady_clock::now();
            if (!m_TrackedPose || !m_TrackedPose->SamePose(pose))
            {
                if (m_TrackedPose)
                {
                    m_CameraPending = true;
                    m_CameraChangedAt = now;
                }
                m_TrackedPose = pose;
            }
            if (m_CameraPending && now - m_CameraChangedAt >= std::chrono::seconds(2)) CommitCamera();
        }

        void UpdateCamera(float deltaTime)
        {
            if (m_UiState->IntroActive) return;

            if (UpdateSceneCamera())
            {
                static_cast<void>(m_UiState->View.Take());
                return;
            }

            m_Camera.SetPosition(m_UiState->CameraPositionM);
            m_Camera.SetYawPitch(m_UiState->CameraYaw, m_UiState->CameraPitch);
            m_Camera.SetFov(m_UiState->CameraFov);
            m_Camera.SetClipPlanes(0.1f, 10000.0f);
            const glm::dvec3 positionBefore = m_Camera.GetPosition();

            if (m_FocusRequest.exchange(false, std::memory_order_relaxed)) BeginFocus();
            if (std::exchange(m_FrameOnLoad, false)) FrameAll(true);
            ProcessViewRequests();
            const float scroll = m_PendingScroll.exchange(0.0f, std::memory_order_relaxed);

            const bool keysEnabled = m_CameraKeysEnabled.load(std::memory_order_relaxed);
            float forward = 0.0f, right = 0.0f, up = 0.0f;
            if (keysEnabled)
            {
                if (m_Input->IsKeyDown(KeyCode::W)) forward += 1.0f;
                if (m_Input->IsKeyDown(KeyCode::S)) forward -= 1.0f;
                if (m_Input->IsKeyDown(KeyCode::D)) right += 1.0f;
                if (m_Input->IsKeyDown(KeyCode::A)) right -= 1.0f;
                if (m_Input->IsKeyDown(KeyCode::E)) up += 1.0f;
                if (m_Input->IsKeyDown(KeyCode::Q)) up -= 1.0f;
            }
            if (m_FocusGuid != 0 && (forward != 0.0f || right != 0.0f || up != 0.0f)) m_FocusGuid = 0;
            if (m_FocusGuid != 0 && scroll != 0.0f)
            {
                m_FocusDistance = std::clamp(m_FocusDistance * std::pow(0.9, static_cast<double>(scroll)), m_FocusMinDistance, 1.0e30);
            }
            else if (scroll != 0.0f)
            {
                m_UiState->CameraSpeedMs = ScaleFlySpeed(m_UiState->CameraSpeedMs, static_cast<double>(scroll));
                m_SpeedReadoutAt.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
            }
            if (forward != 0.0f || right != 0.0f || up != 0.0f)
            {
                m_Camera.ProcessKeyboard(forward, right, up, deltaTime, m_UiState->CameraSpeedMs);
            }

            const float mouseX = m_Input->MouseX();
            const float mouseY = m_Input->MouseY();
            const bool rightDown = m_Input->IsMouseButtonDown(MouseButton::Right);
            if (!rightDown) m_MouseLookActive = false;
            else if (!m_MouseLookActive && m_CameraMouseHover.load(std::memory_order_relaxed)) m_MouseLookActive = true;
            if (m_MouseLookActive)
            {
                const bool orbit = m_FocusGuid != 0 && keysEnabled &&
                                   (m_Input->IsKeyDown(KeyCode::LeftAlt) || m_Input->IsKeyDown(KeyCode::RightAlt));
                if (m_FocusGuid != 0 && !orbit) m_FocusGuid = 0;
                if (m_HasLastMouse)
                {
                    const float dx = mouseX - m_LastMouseX;
                    const float dy = m_LastMouseY - mouseY;
                    m_Camera.ProcessMouse(dx, dy, m_UiState->CameraMouseSensitivity);
                }
                m_HasLastMouse = true;
            }
            else
            {
                m_HasLastMouse = false;
            }
            ApplyPan(mouseX, mouseY);
            m_LastMouseX = mouseX;
            m_LastMouseY = mouseY;

            if (m_FocusGuid != 0) UpdateFocus();
            CrossWormholeThroats(positionBefore);

            m_UiState->CameraPositionM = m_Camera.GetPosition();
            m_UiState->CameraYaw = m_Camera.GetYaw();
            m_UiState->CameraPitch = m_Camera.GetPitch();
            PublishView();
        }

        // A camera move that reaches a wormhole's throat continues out of the paired mouth (or stops at an unpaired
        // one), turned as the crossing turns directions (CrossWormholes, docs/notes/wormhole.md)
        void CrossWormholeThroats(const glm::dvec3& previous)
        {
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return;
            std::vector<MouthView> mouths;
            {
                const auto sceneLock = sim->Runner->AcquireSnapshot();
                mouths = CollectMouths(*sceneLock);
            }
            if (mouths.empty()) return;
            const auto crossing = CrossWormholes(mouths, previous, m_Camera.GetPosition(), glm::dvec3(m_Camera.GetFront()),
                                                 glm::dvec3(m_Camera.GetUp()));
            if (!crossing) return;
            m_Camera.SetPosition(crossing->Position);
            if (crossing->To >= 0)
            {
                const auto [yaw, pitch] = YawPitchOf(crossing->Front);
                m_Camera.SetYawPitch(yaw, std::clamp(pitch, -89.0f, 89.0f));
                m_FocusGuid = 0;
            }
        }

        void ApplyPan(const float mouseX, const float mouseY)
        {
            const bool middleDown = m_Input->IsMouseButtonDown(MouseButton::Middle);
            if (!middleDown)
            {
                m_PanActive = false;
                return;
            }
            if (!m_PanActive)
            {
                if (!m_CameraMouseHover.load(std::memory_order_relaxed)) return;
                m_PanActive = true;
                m_PanDistanceM = PanReferenceDistance();
                return;
            }
            const double height = static_cast<double>(m_UiState->ViewportScreenMax.y - m_UiState->ViewportScreenMin.y);
            const double perPixel = PanPerPixel(m_PanDistanceM, m_Camera.GetFov(), height);
            const double dx = static_cast<double>(mouseX - m_LastMouseX) * perPixel;
            const double dy = static_cast<double>(mouseY - m_LastMouseY) * perPixel;
            if (dx == 0.0 && dy == 0.0) return;
            m_FocusGuid = 0;
            m_Camera.SetPosition(m_Camera.GetPosition() - glm::dvec3(m_Camera.GetRight()) * dx + glm::dvec3(m_Camera.GetUp()) * dy);
        }

        [[nodiscard]] double PanReferenceDistance()
        {
            const auto fallback = std::max(m_UiState->CameraSpeedMs, 1.0);
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return fallback;
            const auto sceneLock = sim->Runner->AcquireSnapshot();
            const Scene& scene = *sceneLock;
            const auto selected = scene.FindByGuid(m_UiState->SelectedEntityGuid);
            if (scene.IsValid(selected))
            {
                if (const auto* transform = scene.Registry().try_get<const TransformComponent>(selected))
                    return std::max(glm::distance(transform->Position, m_Camera.GetPosition()), 1.0);
            }
            if (const auto bounds = SceneBounds(scene)) return std::max(glm::distance(bounds->Center, m_Camera.GetPosition()), 1.0);
            return fallback;
        }

        [[nodiscard]] std::optional<BoundingSphere> SceneBounds(const Scene& scene) const
        {
            std::vector<BoundingSphere> spheres;
            const auto radiusOverride = MeshRadiusOverride();
            for (auto [entity, transform] : scene.Registry().view<const TransformComponent>().each())
                spheres.push_back({transform.Position, BoundingRadiusOf(scene, entity, radiusOverride)});
            return EnclosingSphere(spheres);
        }

        void ProcessViewRequests()
        {
            for (const auto& request : m_UiState->View.Take())
            {
                switch (request.What)
                {
                case ViewRequest::Kind::FrameAll: FrameAll(); break;
                case ViewRequest::Kind::Snap: SnapToAxis(static_cast<ViewAxis>(request.Index)); break;
                case ViewRequest::Kind::StoreBookmark: StoreBookmark(static_cast<std::size_t>(request.Index)); break;
                case ViewRequest::Kind::RecallBookmark: RecallBookmark(static_cast<std::size_t>(request.Index)); break;
                }
            }
        }

        void StoreBookmark(const std::size_t slot)
        {
            const CameraBookmark bookmark{m_Camera.GetPosition(), m_Camera.GetYaw(), m_Camera.GetPitch(), m_Camera.GetFov(),
                                          m_UiState->CameraSpeedMs};
            if (!m_Bookmarks.Set(slot, bookmark)) return;
            m_BookmarksDirty = true;
            m_UiState->CameraBookmarkMask.store(m_Bookmarks.Mask(), std::memory_order_relaxed);
            m_Logger->Notifications()->Post(NotificationKind::Info, std::format("Camera bookmark {} stored", slot + 1), {}, 0.0f,
                                            "view-bookmark");
        }

        void RecallBookmark(const std::size_t slot)
        {
            const auto bookmark = m_Bookmarks.Get(slot);
            if (!bookmark)
            {
                m_Logger->Notifications()->Post(NotificationKind::Info, std::format("Camera bookmark {} is empty", slot + 1),
                                                "Ctrl+number stores the current view", 0.0f, "view-bookmark");
                return;
            }
            m_FocusGuid = 0;
            m_Camera.SetPosition(bookmark->PositionM);
            m_Camera.SetYawPitch(bookmark->Yaw, bookmark->Pitch);
            m_Camera.SetFov(bookmark->Fov);
            m_UiState->CameraFov = bookmark->Fov;
            if (bookmark->SpeedMs > 0.0) m_UiState->CameraSpeedMs = ClampFlySpeed(bookmark->SpeedMs);
        }

        void SyncBookmarkExtension(SimulationRunner& runner, const Scene& scene)
        {
            if (scene.ExtensionRevision() == m_BookmarkRevision && !m_BookmarksDirty) return;
            m_BookmarkRevision = scene.ExtensionRevision();
            const bool edited = std::exchange(m_BookmarksDirty, false);
            if (CameraBookmarks::FromScene(scene) == m_Bookmarks) return;
            auto write = [bookmarks = m_Bookmarks](Scene& target) { bookmarks.WriteTo(target); };
            if (edited) runner.EnqueueEdit(std::move(write));
            else runner.EnqueueSystemEdit(std::move(write), false);
        }

        void ResetBookmarks(CameraBookmarks bookmarks)
        {
            m_Bookmarks = std::move(bookmarks);
            m_BookmarksDirty = true;
            m_UiState->CameraBookmarkMask.store(m_Bookmarks.Mask(), std::memory_order_relaxed);
        }

        void SnapToAxis(const ViewAxis axis)
        {
            glm::dvec3 pivot = m_Camera.GetPosition();
            if (const auto sim = m_Sim.Load(); sim->Runner)
            {
                const auto sceneLock = sim->Runner->AcquireSnapshot();
                const Scene& scene = *sceneLock;
                const auto selected = scene.FindByGuid(m_UiState->SelectedEntityGuid);
                if (scene.IsValid(selected) && scene.Registry().all_of<TransformComponent>(selected))
                    pivot = scene.Registry().get<TransformComponent>(selected).Position;
                else if (const auto bounds = SceneBounds(scene)) pivot = bounds->Center;
            }
            m_FocusGuid = 0;
            const auto snapped = SnapView(m_Camera.GetPosition(), pivot, axis, m_Camera.GetYaw());
            m_Camera.SetPosition(snapped.PositionM);
            m_Camera.SetYawPitch(snapped.Angles.Yaw, snapped.Angles.Pitch);
        }

        void FrameAll(const bool quiet = false)
        {
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return;
            std::optional<BoundingSphere> bounds;
            {
                const auto sceneLock = sim->Runner->AcquireSnapshot();
                bounds = SceneBounds(*sceneLock);
            }
            if (!bounds)
            {
                if (quiet) return;
                m_Logger->Notifications()->Post(NotificationKind::Info, "Nothing to frame", {}, 0.0f, "view-frame");
                return;
            }
            const float width = m_UiState->ViewportScreenMax.x - m_UiState->ViewportScreenMin.x;
            const float height = m_UiState->ViewportScreenMax.y - m_UiState->ViewportScreenMin.y;
            const double aspect = width > 0.0f && height > 0.0f ? static_cast<double>(width / height) : 16.0 / 9.0;
            const double distance = FrameDistance(bounds->Radius, m_Camera.GetFov(), aspect);
            m_FocusGuid = 0;
            m_Camera.SetPosition(bounds->Center - glm::dvec3(m_Camera.GetFront()) * distance);
        }

        std::optional<std::pair<glm::dvec3, double>> FindFocusTarget(std::uint64_t guid)
        {
            const auto sim = m_Sim.Load();
            if (!sim->Runner || guid == 0) return std::nullopt;
            const auto sceneLock = sim->Runner->AcquireSnapshot();
            const Scene& scene = *sceneLock;
            const auto entity = scene.FindByGuid(guid);
            if (!scene.IsValid(entity)) return std::nullopt;
            const auto* transform = scene.Registry().try_get<const TransformComponent>(entity);
            if (!transform) return std::nullopt;

            const double radius = BoundingRadiusOf(scene, entity, MeshRadiusOverride());
            return std::pair{transform->Position, std::max(radius, 0.01)};
        }

        void BeginFocus()
        {
            const auto target = FindFocusTarget(m_UiState->SelectedEntityGuid);
            if (!target) return;
            m_FocusGuid = m_UiState->SelectedEntityGuid;
            const double halfFov = static_cast<double>(glm::radians(m_Camera.GetFov())) * 0.5;
            m_FocusDistance = target->second / std::sin(halfFov) * 1.5;
            m_FocusMinDistance = target->second * 0.5;
        }

        void UpdateFocus()
        {
            const auto target = FindFocusTarget(m_FocusGuid);
            if (!target)
            {
                m_FocusGuid = 0;
                return;
            }
            m_Camera.SetPosition(target->first - glm::dvec3(m_Camera.GetFront()) * m_FocusDistance);
        }

        bool UpdateSceneCamera()
        {
            m_UiState->SceneCameraActive = false;
            m_ObserverGuid = 0;
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return false;
            const bool playing = !sim->Runner->IsPaused();
            const bool possess = m_UiState->PossessSceneCamera || m_UiState->ExportActive;
            const bool exportDefault = m_UiState->ExitWhenExportDone && !m_EditorViewPinned;
            if (!m_UiState->PreviewSceneCamera && !(playing && possess) && !exportDefault) return false;

            const auto snapshot = sim->Runner->AcquireSnapshot();
            if (!snapshot) return false;
            const auto view = FindPrimarySceneCamera(*snapshot);
            if (!view) return false;

            const RenderFrame frame = RenderFrame::ForScene(*snapshot, m_RenderSettings->Effective().LengthUnit,
                                                            view->PositionM);
            m_Camera.SetView(view->PositionM, view->Front, view->Up);
            m_Camera.SetFov(view->Fov);
            m_Camera.SetClipPlanes(frame.ToRenderLength(view->NearPlaneM), frame.ToRenderLength(view->FarPlaneM));
            m_HasLastMouse = false;
            m_UiState->SceneCameraActive = true;
            m_ObserverGuid = view->Guid;
            PublishView();
            return true;
        }

        void RecordPaths(const bool shown, const bool playing, const std::uint64_t sceneKey, const Scene& scene)
        {
            constexpr auto kMinInterval = std::chrono::milliseconds(15);
            const auto now = std::chrono::steady_clock::now();
            if (!shown)
            {
                if (std::exchange(m_PathsRecording, false)) m_Pipeline.ClearObjectPaths();
                return;
            }
            if (!playing) return;
            if (m_PathsRecording && (sceneKey == m_LastPathKey || now - m_LastPathTime < kMinInterval)) return;
            m_PathsRecording = true;
            m_LastPathKey = sceneKey;
            m_LastPathTime = now;
            m_Pipeline.RecordObjectPaths(scene);
        }

        // What the camera's observer measures, for the camera window; the renderer applies the same observer.
        void PublishObserverReadout(const RenderSettings& render, const std::uint64_t sceneKey)
        {
            GPP::ProfileZone zone("Observer.Readout");
            const auto sim = m_Sim.Load();
            if (!sim->Runner) return;
            SignatureHasher key;
            key.Value(sceneKey);
            key.Value(render.Solution);
            key.Value(render.Observer);
            key.Value(render.ObserverOrbit);
            key.Value(render.TransportMode);
            key.Value(m_UiState->ViewPositionM);
            key.Value(m_ObserverGuid);
            const auto digest = key.Digest();
            if (m_ReadoutKeyValid && digest == m_ReadoutKey) return;
            m_ReadoutKey = digest;
            m_ReadoutKeyValid = true;
            const auto snapshot = sim->Runner->AcquireSnapshot();
            auto readout = ComputeObserverReadout(
                *snapshot, static_cast<std::int32_t>(render.Solution), static_cast<ObserverKind>(render.Observer),
                static_cast<OrbitDirection>(render.ObserverOrbit), m_UiState->ViewPositionM, m_ObserverGuid);
            readout.Rendered = render.TransportMode == Transport::Integrated;
            m_UiState->Observer.Publish(std::move(readout));
        }

        void PublishView()
        {
            m_UiState->ViewPositionM = m_Camera.GetPosition();
            m_UiState->ViewFront = m_Camera.GetFront();
            m_UiState->ViewUp = m_Camera.GetUp();
            m_UiState->ViewFov = m_Camera.GetFov();
        }

        std::shared_ptr<Renderer> m_Renderer;
        std::shared_ptr<SceneManager> m_Scenes;
        std::shared_ptr<InputState> m_Input;
        std::shared_ptr<UiState> m_UiState;
        std::shared_ptr<AppStateService> m_AppState;
        std::shared_ptr<AssetDirectories> m_Assets;
        ScriptInputBridge m_ScriptInput;
        int m_FocusEscGrace = 0;
        bool m_FocusShown = false;
        std::string m_FocusLayout;
        const char* m_SavedIniFile = nullptr;
        std::uint64_t m_InputMapKey{0};
        std::optional<SceneCameraPose> m_TrackedPose;
        bool m_EditorViewPinned = false;
        bool m_FrameOnLoad = false;
        bool m_CameraPending = false;
        std::chrono::steady_clock::time_point m_CameraChangedAt;
        std::shared_ptr<RenderSettingsService> m_RenderSettings;
        std::shared_ptr<MeshCache> m_Meshes;
        SceneLoader m_Loader;
        std::chrono::steady_clock::time_point m_AttachTime;
        bool m_ShadersReady = false;
        RenderPipeline m_Pipeline;
        ExportController m_Export;
        std::shared_ptr<EventDispatcher> m_Dispatcher;

        LatestValue<ViewportFrameParams> m_FrameParams; // UI -> viewport: camera + render settings
        LatestValue<SimBinding> m_Sim;                  // UI -> viewport: which simulation to draw

        // ---- UI thread only ----
        std::chrono::steady_clock::time_point m_LastRenderWrite;
        FrameGovernor m_Governor;
        int m_SceneCounter{0};
        Camera m_Camera;
        bool m_HasLastMouse{false};
        bool m_MouseLookActive{false};
        std::uint64_t m_FocusGuid{0};
        std::uint64_t m_ObserverGuid{0}; // possessed scene camera entity while it is active
        std::uint64_t m_LastInputs{0};
        std::uint64_t m_LastPathKey{0};
        std::chrono::steady_clock::time_point m_LastPathTime;
        bool m_PathsRecording{false};
        std::uint64_t m_ReadoutKey{0};
        bool m_ReadoutKeyValid{false};
        std::uint64_t m_StillHash{0};
        std::chrono::steady_clock::time_point m_StillSince;
        RefinementLadder m_Ladder;
        LadderStep m_LastStep;
        int m_LoggedRung{-1};
        float m_LoggedScale{0.0f};
        bool m_LoggedIdle{false};
        std::uint32_t m_LoggedSamples{0};
        RenderContext m_ActiveContext{RenderContext::Edit};
        double m_FocusDistance{10.0};
        double m_FocusMinDistance{0.1};
        std::atomic<bool> m_FocusRequest{false};
        std::atomic<float> m_PendingScroll{0.0f};
        std::atomic<bool> m_CameraKeysEnabled{false};
        std::atomic<bool> m_CameraMouseHover{false};
        std::atomic<std::chrono::steady_clock::rep> m_SpeedReadoutAt{0};
        bool m_PanActive{false};
        static constexpr float kPickRepeatPx = 4.0f;
        static constexpr float kBoxDragPx = 6.0f;
        bool m_BoxCandidate{false};
        bool m_BoxActive{false};
        ImVec2 m_BoxStart{0.0f, 0.0f};
        glm::vec2 m_LastPickMouse{0.0f};
        bool m_LastPickValid{false};
        bool m_RayInspect{false};
        RayInspection m_Inspection;
        glm::vec2 m_InspectedPixel{0.0f};
        glm::dvec3 m_InspectedFrom{0.0};
        std::shared_ptr<const std::vector<OverlaySegment>> m_RayLines;
        bool m_SplitDragging{false};
        CameraBookmarks m_Bookmarks;
        bool m_BookmarksDirty{false};
        std::uint64_t m_BookmarkRevision{0};
        double m_PanDistanceM{1.0};
        float m_LastMouseX{0.0f};
        float m_LastMouseY{0.0f};
    };
}

GPP_DEFINE_HOT_RELOAD_LAYER(ViewportLayer)
