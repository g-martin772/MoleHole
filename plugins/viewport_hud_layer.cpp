#include <imgui.h>

import GPP;
import MoleHole;
import glm;
import std;

#include <gpp/hot_reload_export.h>

using namespace GPP;
using namespace MoleHole;

namespace
{
    glm::mat4 BuildViewProjection(const UiState& state, float aspect, const RenderFrame& frame)
    {
        glm::mat4 projection = glm::perspective(glm::radians(state.ViewFov), aspect, 0.1f, 10000.0f);
        const glm::vec3 position = frame.ToRender(state.ViewPositionM);
        return projection * glm::lookAt(position, position + state.ViewFront, state.ViewUp);
    }

    bool WorldToScreen(const glm::dvec3& worldM, const UiState& state, const float aspect, const glm::vec2& min,
                       const glm::vec2& max, ImVec2& screenPos)
    {
        const glm::dvec3 front = glm::normalize(glm::dvec3(state.ViewFront));
        const glm::dvec3 right = glm::normalize(glm::cross(front, glm::dvec3(state.ViewUp)));
        const glm::dvec3 up = glm::cross(right, front);
        const glm::dvec3 offset = worldM - state.ViewPositionM;
        const double depth = glm::dot(offset, front);
        if (!(depth > 0.0)) return false;
        const double tanHalf = std::tan(0.5 * glm::radians(static_cast<double>(state.ViewFov)));
        const double x = glm::dot(offset, right) / (depth * tanHalf * aspect);
        const double y = glm::dot(offset, up) / (depth * tanHalf);
        if (std::abs(x) > 1.0 || std::abs(y) > 1.0) return false;
        screenPos.x = min.x + static_cast<float>(x * 0.5 + 0.5) * (max.x - min.x);
        screenPos.y = min.y + static_cast<float>(0.5 - y * 0.5) * (max.y - min.y);
        return true;
    }

    bool ProjectLine(glm::vec4 a, glm::vec4 b, const glm::vec2& min, const glm::vec2& max, ImVec2& outA, ImVec2& outB)
    {
        constexpr float kNear = 0.01f;
        if (a.w < kNear && b.w < kNear) return false;
        if (a.w < kNear) a = glm::mix(a, b, (kNear - a.w) / (b.w - a.w));
        else if (b.w < kNear) b = glm::mix(b, a, (kNear - b.w) / (a.w - b.w));
        const auto toScreen = [&](const glm::vec4& c)
        {
            const glm::vec2 ndc = glm::vec2(c) / c.w;
            return ImVec2(min.x + (ndc.x * 0.5f + 0.5f) * (max.x - min.x),
                          min.y + (1.0f - (ndc.y * 0.5f + 0.5f)) * (max.y - min.y));
        };
        outA = toScreen(a);
        outB = toScreen(b);
        return true;
    }

    void DrawCameraFrustum(ImDrawList* list, const TransformComponent& transform, const CameraComponent& camera,
                           const RenderFrame& frame, const glm::mat4& viewProj, const glm::vec2& min, const glm::vec2& max, float aspect,
                           ImU32 color, float thickness)
    {
        const glm::quat rotation = glm::normalize(transform.Rotation);
        const glm::vec3 right = rotation * glm::vec3(1.0f, 0.0f, 0.0f);
        const glm::vec3 up = rotation * glm::vec3(0.0f, 1.0f, 0.0f);
        const glm::vec3 front = rotation * glm::vec3(0.0f, 0.0f, -1.0f);
        constexpr float kDepth = 2.0f;
        const float halfH = std::tan(glm::radians(camera.Fov) * 0.5f) * kDepth;
        const float halfW = halfH * aspect;
        const glm::vec3 apex = frame.ToRender(transform.Position);
        const glm::vec3 center = apex + front * kDepth;
        const glm::vec3 corners[4] = {center + right * halfW + up * halfH, center - right * halfW + up * halfH,
                                      center - right * halfW - up * halfH, center + right * halfW - up * halfH};
        const glm::vec3 tip = center + up * (halfH * 1.35f);

        const auto line = [&](const glm::vec3& a, const glm::vec3& b)
        {
            ImVec2 pa, pb;
            if (ProjectLine(viewProj * glm::vec4(a, 1.0f), viewProj * glm::vec4(b, 1.0f), min, max, pa, pb))
                list->AddLine(pa, pb, color, thickness);
        };
        for (int i = 0; i < 4; ++i)
        {
            line(apex, corners[i]);
            line(corners[i], corners[(i + 1) % 4]);
        }
        line(corners[0], tip);
        line(corners[1], tip);
        line(apex, center);
    }

    ImU32 HudColor(const std::array<float, 4>& color)
    {
        return ImGui::GetColorU32(ImVec4(color[0], color[1], color[2], color[3]));
    }

    void DrawScriptHud(ImDrawList* list, const HudFrame& frame, const glm::vec2& min, const glm::vec2& max)
    {
        const float width = max.x - min.x;
        const float height = max.y - min.y;
        const auto point = [&](const HudCommand& command, const float x, const float y)
        {
            switch (command.Space)
            {
                case HudSpace::Left: return ImVec2(min.x + x * height, min.y + y * height);
                case HudSpace::Center: return ImVec2(min.x + width * 0.5f + x * height, min.y + y * height);
                case HudSpace::Right: return ImVec2(max.x + x * height, min.y + y * height);
                case HudSpace::Screen: break;
            }
            return ImVec2(min.x + x * width, min.y + y * height);
        };
        const float textScale = height / 720.0f;
        ImFont* font = ImGui::GetFont();
        for (const auto& command : frame.Commands)
        {
            const ImU32 color = HudColor(command.Color);
            const float unitX = command.Space == HudSpace::Screen ? width : height;
            const ImVec2 origin = point(command, command.X, command.Y);
            switch (command.Kind)
            {
                case HudKind::Text:
                {
                    const float size = std::max(command.Size * textScale, 6.0f);
                    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, command.Text.c_str());
                    ImVec2 at = origin;
                    if (command.Align == HudAlign::Center) at.x -= extent.x * 0.5f;
                    else if (command.Align == HudAlign::Right) at.x -= extent.x;
                    list->AddText(font, size, ImVec2(at.x, at.y - extent.y * 0.5f), color, command.Text.c_str());
                    break;
                }
                case HudKind::Line:
                    list->AddLine(origin, point(command, command.A, command.B), color, command.Thickness);
                    break;
                case HudKind::Rect:
                {
                    const ImVec2 corner(origin.x + command.A * unitX, origin.y + command.B * height);
                    if (command.Filled) list->AddRectFilled(origin, corner, color);
                    else list->AddRect(origin, corner, color, 0.0f, 0, command.Thickness);
                    break;
                }
                case HudKind::Circle:
                    if (command.Filled) list->AddCircleFilled(origin, command.A * height, color, 48);
                    else list->AddCircle(origin, command.A * height, color, 48, command.Thickness);
                    break;
                case HudKind::Arc:
                {
                    constexpr float kQuarter = 1.5707963f;
                    const float from = glm::radians(command.B) - kQuarter;
                    const float to = glm::radians(command.C) - kQuarter;
                    list->PathArcTo(origin, command.A * height, std::min(from, to), std::max(from, to), 32);
                    list->PathStroke(color, 0, command.Thickness);
                    break;
                }
            }
        }
    }

    struct ViewportHudLayer final : public HotReloadableLayer
    {
        using Dependencies = std::tuple<Logger, SceneManager, UiState, RenderSettingsService>;

        ViewportHudLayer(const std::shared_ptr<Logger>& logger, std::shared_ptr<SceneManager> scenes,
                         std::shared_ptr<UiState> uiState, std::shared_ptr<RenderSettingsService> renderSettings)
            : HotReloadableLayer(logger), m_Scenes(std::move(scenes)), m_UiState(std::move(uiState)),
              m_RenderSettings(std::move(renderSettings))
        {
        }

        void OnUiRender() override
        {
            if (m_UiState->CurrentSceneName.empty()) return;
            const auto runner = m_Scenes->GetSimulation(m_UiState->CurrentSceneName);
            if (!runner) return;

            const glm::vec2 min = m_UiState->ViewportScreenMin;
            const glm::vec2 max = m_UiState->ViewportScreenMax;
            const float width = max.x - min.x;
            const float height = max.y - min.y;
            if (width <= 1.0f || height <= 1.0f) return;

            auto sceneLock = runner->LockRenderScene();
            const Scene& scene = *sceneLock;
            const RenderFrame frame = RenderFrame::ForScene(scene, m_RenderSettings->Effective().LengthUnit,
                                                            m_UiState->ViewPositionM);
            const glm::mat4 viewProj = BuildViewProjection(*m_UiState, width / height, frame);

            if (!m_UiState->ViewportVisible) return;
            // in Viewport window: popups cover labels
            const bool windowOpen = ImGui::Begin("Viewport");
            struct WindowEnd
            {
                ~WindowEnd() { ImGui::End(); }
            } windowEnd;
            if (!windowOpen) return;
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRect(ImVec2(min.x, min.y), ImVec2(max.x, max.y), true);

            constexpr ImU32 colBg = IM_COL32(20, 20, 20, 180);
            constexpr ImU32 colBorder = IM_COL32(180, 100, 40, 200);
            constexpr ImU32 colName = IM_COL32(255, 255, 255, 230);
            constexpr ImU32 colDot = IM_COL32(180, 100, 40, 230);
            constexpr float padding = 6.0f;
            constexpr float lineHeight = 16.0f;

            DrawWarnings(drawList, CollectRenderWarnings(scene, m_RenderSettings->Effective().Solution), max);
            if (m_RenderSettings->Effective().ShowTidalAxes)
            {
                if (const auto readout = m_UiState->Observer.Load(); readout && readout->Tidal)
                {
                    DrawTidalGizmo(drawList, *readout->Tidal, *m_UiState, ImVec2(min.x + 72.0f, max.y - 92.0f), 48.0f);
                }
            }

            if (m_UiState->ShowCameraGizmos)
            {
                for (auto [entity, transform, camera, metadata] :
                     scene.Registry().view<const TransformComponent, const CameraComponent, const MetadataComponent>().each())
                {
                    if (camera.Primary && m_UiState->SceneCameraActive) continue;
                    if (IsHidden(scene, entity)) continue;
                    const bool selected = metadata.Guid == m_UiState->SelectedEntityGuid;
                    const ImU32 color = selected ? IM_COL32(255, 190, 90, 255)
                                        : camera.Primary ? IM_COL32(230, 140, 50, 220)
                                                         : IM_COL32(150, 170, 200, 200);
                    DrawCameraFrustum(drawList, transform, camera, frame, viewProj, min, max, width / height, color,
                                      selected ? 2.0f : 1.4f);
                }
            }

            const auto scripts = runner->GetModule<ScriptSimulationModule>();
            const auto drawScriptHud = [&]
            {
                if (!scripts) return;
                if (const auto frame = scripts->HudSnapshot(); !frame->Commands.empty())
                    DrawScriptHud(drawList, *frame, min, max);
            };

            if (!m_UiState->ShowViewportHud)
            {
                drawScriptHud();
                drawList->PopClipRect();
                return;
            }

            for (auto [entity, transform, metadata] :
                 scene.Registry().view<const TransformComponent, const MetadataComponent>().each())
            {
                if (IsHidden(scene, entity)) continue;
                ImVec2 screenPos;
                if (!WorldToScreen(transform.Position, *m_UiState, width / height, min, max, screenPos)) continue;

                std::vector<std::string> lines;
                const auto length = [](const double metres) { return Units::FormatQuantity(metres, Units::Dimension::Length, 4); };
                lines.emplace_back("(" + length(transform.Position.x) + ", " + length(transform.Position.y) + ", "
                                   + length(transform.Position.z) + ")");

                if (const auto* blackHole = scene.Registry().try_get<const BlackHoleComponent>(entity))
                {
                    lines.emplace_back("mass " + Units::FormatQuantity(blackHole->Mass, Units::Dimension::Mass, 4)
                                       + "  a* " + Units::FormatNumber(blackHole->Spin, 3));
                }
                if (const auto* body = scene.Registry().try_get<const RigidBodyComponent>(entity))
                {
                    lines.emplace_back("mass " + Units::FormatQuantity(body->Mass, Units::Dimension::Mass, 4));
                }
                if (const auto tidal = BodyTidalSample(scene, entity))
                {
                    std::string line = std::format("tidal stretch {:.3g} s⁻²", -std::min(tidal->EigenvaluesS2[0], 0.0));
                    if (const auto* sphere = scene.Registry().try_get<const SphereComponent>(entity))
                    {
                        line += std::format(", {:.3g} g⊕ across R", TidalStretchAcrossMs2(*tidal, sphere->Radius) / EarthSurfaceGravity());
                    }
                    lines.push_back(std::move(line));
                }
                // Stage 4 (docs/notes/tidal_forces.md §7): how close the body is to its Roche limit
                if (const auto* response = scene.Registry().try_get<const TidalResponseComponent>(entity); response && response->Stress > 0.0)
                {
                    lines.push_back(std::format("Roche stress {:.2f}{}", response->Stress,
                                                response->Stress >= 1.0 ? (response->Breakup ? "  breaking up" : "  past the limit") : ""));
                }

                const std::string& name = metadata.Name.empty() ? metadata.TypeTag : metadata.Name;
                float panelWidth = padding * 2.0f + ImGui::CalcTextSize(name.c_str()).x;
                for (const auto& line : lines)
                    panelWidth = std::max(panelWidth, padding * 2.0f + ImGui::CalcTextSize(line.c_str()).x);
                const float panelHeight = padding * 2.0f + lineHeight * (1.0f + static_cast<float>(lines.size()));

                ImVec2 panelMin(screenPos.x + 14.0f, screenPos.y - panelHeight * 0.5f);
                ImVec2 panelMax(panelMin.x + panelWidth, panelMin.y + panelHeight);

                drawList->AddCircleFilled(screenPos, 3.0f, colDot);
                drawList->AddRectFilled(panelMin, panelMax, colBg, 4.0f);
                drawList->AddRect(panelMin, panelMax, colBorder, 4.0f, 0, 1.0f);

                float cursorY = panelMin.y + padding;
                drawList->AddText(ImVec2(panelMin.x + padding, cursorY), colName, name.c_str());
                cursorY += lineHeight;
                for (const auto& line : lines)
                {
                    drawList->AddText(ImVec2(panelMin.x + padding, cursorY), colName, line.c_str());
                    cursorY += lineHeight;
                }
            }

            drawScriptHud();
            drawList->PopClipRect();
        }

    private:
        // The camera observer's tidal axes as seen in the view (docs/notes/tidal_forces.md): red stretches, blue
        // squeezes, each axis as long as its eigenvalue relative to the strongest; the near half is drawn solid.
        static void DrawTidalGizmo(ImDrawList* list, const TidalSample& tidal, const UiState& state, const ImVec2 center,
                                   const float radius)
        {
            const glm::dvec3 front = glm::normalize(glm::dvec3(state.ViewFront));
            const glm::dvec3 right = glm::normalize(glm::cross(front, glm::dvec3(state.ViewUp)));
            const glm::dvec3 up = glm::cross(right, front);
            const auto& lambda = tidal.EigenvaluesS2;
            const double strongest = std::max({std::abs(lambda[0]), std::abs(lambda[1]), std::abs(lambda[2])});
            if (!(strongest > 0.0)) return;
            list->AddCircleFilled(center, radius + 14.0f, IM_COL32(20, 20, 20, 150));
            for (std::size_t k = 0; k < 3; ++k)
            {
                const bool stretch = lambda[k] < 0.0;
                const float length = radius * static_cast<float>(std::abs(lambda[k]) / strongest);
                const glm::dvec3& axis = tidal.AxesWorld[k];
                const ImVec2 offset(length * static_cast<float>(glm::dot(axis, right)), -length * static_cast<float>(glm::dot(axis, up)));
                const ImU32 color = stretch ? IM_COL32(255, 90, 64, 255) : IM_COL32(77, 153, 255, 255);
                const ImU32 dim = stretch ? IM_COL32(255, 90, 64, 110) : IM_COL32(77, 153, 255, 110);
                // The half pointing towards the viewer is solid
                const bool towards = glm::dot(axis, front) < 0.0;
                list->AddLine(center, ImVec2(center.x + offset.x, center.y + offset.y), towards ? color : dim, 2.5f);
                list->AddLine(center, ImVec2(center.x - offset.x, center.y - offset.y), towards ? dim : color, 2.5f);
            }
            const std::string label = std::format("tidal {:.2g} s⁻²", strongest);
            const ImVec2 size = ImGui::CalcTextSize(label.c_str());
            list->AddText(ImVec2(center.x - size.x * 0.5f, center.y + radius + 16.0f), IM_COL32(230, 230, 230, 230), label.c_str());
        }

        static void DrawWarnings(ImDrawList* list, const std::vector<std::string>& warnings, const glm::vec2& corner)
        {
            constexpr float padding = 6.0f;
            float bottom = corner.y - 10.0f;
            for (const auto& warning : warnings)
            {
                const ImVec2 size = ImGui::CalcTextSize(warning.c_str());
                const ImVec2 max(corner.x - 10.0f, bottom);
                const ImVec2 min(max.x - size.x - padding * 2.0f, bottom - size.y - padding * 2.0f);
                list->AddRectFilled(min, max, IM_COL32(60, 40, 10, 200), 4.0f);
                list->AddRect(min, max, IM_COL32(240, 170, 60, 230), 4.0f, 0, 1.0f);
                list->AddText(ImVec2(min.x + padding, min.y + padding), IM_COL32(255, 215, 140, 255), warning.c_str());
                bottom = min.y - 4.0f;
            }
        }

        std::shared_ptr<SceneManager> m_Scenes;
        std::shared_ptr<UiState> m_UiState;
        std::shared_ptr<RenderSettingsService> m_RenderSettings;
    };
}

GPP_DEFINE_HOT_RELOAD_LAYER(ViewportHudLayer)
