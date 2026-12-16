/**
 * @file        ui/overlay/shader_compile_indicator.cpp
 * @brief       Shader compilation indicator. See shader_compile_indicator.h.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/overlay/shader_compile_indicator.h>

#include <algorithm>
#include <cmath>

#include <imgui.h>

#include <rex/cvar.h>
#include <rex/ui/shader_compile_activity.h>

REXCVAR_DEFINE_BOOL(ui_shader_compile_indicator, true, "UI",
                    "Show a faint \"Compiling shaders...\" at the bottom of the screen while "
                    "shaders the game needs are being made in the background (the reason for a "
                    "brief stutter or missing objects), after it has lasted half a second")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::ui {

namespace {
constexpr float kFadeInSeconds = 0.25f;
constexpr float kFadeOutSeconds = 0.6f;
}  // namespace

ShaderCompileIndicatorDialog::ShaderCompileIndicatorDialog(ImGuiDrawer* drawer)
    : ImGuiDialog(drawer) {
  SetShaderCompileIndicatorListener([drawer] { drawer->RequestActivityUpdate(); });
  // AddDialog ran in the base constructor, when IsActive was still the base's.
  drawer->RequestActivityUpdate();
}

ShaderCompileIndicatorDialog::~ShaderCompileIndicatorDialog() {
  SetShaderCompileIndicatorListener({});
}

bool ShaderCompileIndicatorDialog::IsActive() const {
  return REXCVAR_GET(ui_shader_compile_indicator) &&
         (IsShaderCompileIndicatorShown() || alpha_ > 0.0f);
}

void ShaderCompileIndicatorDialog::OnDraw(ImGuiIO& io) {
  const bool shown = REXCVAR_GET(ui_shader_compile_indicator) && IsShaderCompileIndicatorShown();
  const float step = std::max(io.DeltaTime, 0.0f);
  alpha_ = shown ? std::min(1.0f, alpha_ + step / kFadeInSeconds)
                 : std::max(0.0f, alpha_ - step / kFadeOutSeconds);
  if (alpha_ <= 0.0f) {
    return;
  }
  const ShaderCompileStyle& s = imgui_drawer()->style().shader_compile;
  const char* label = s.label ? s.label : "Compiling shaders...";
  const ImVec2 size = ImGui::CalcTextSize(label);
  const ImVec2 pos(std::floor((io.DisplaySize.x - size.x) * 0.5f),
                   std::floor(io.DisplaySize.y * (1.0f - s.bottom_margin) - size.y));
  ImDrawList* draw_list = ImGui::GetForegroundDrawList();
  ImVec4 shadow = s.shadow;
  shadow.w *= alpha_;
  ImVec4 text = s.text;
  text.w *= alpha_;
  draw_list->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f), ImGui::GetColorU32(shadow), label);
  draw_list->AddText(pos, ImGui::GetColorU32(text), label);
}

}  // namespace rex::ui
