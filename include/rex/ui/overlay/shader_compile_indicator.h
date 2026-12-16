#pragma once
/**
 * @file        rex/ui/overlay/shader_compile_indicator.h
 * @brief       Faint "Compiling shaders..." text while shaders the game needs are being made
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/imgui_dialog.h>

namespace rex::ui {

// Text only, no window: takes no input and never asks for the mouse (titles' mouse look reads
// WantCaptureMouse). Active, and so drawn, only while shown or fading out (ui_shader_compile_indicator).
class ShaderCompileIndicatorDialog final : public ImGuiDialog {
 public:
  explicit ShaderCompileIndicatorDialog(ImGuiDrawer* drawer);
  ~ShaderCompileIndicatorDialog() override;

  bool IsActive() const override;
  bool WantsContinuousRepaint() const override { return IsActive(); }

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  float alpha_ = 0.0f;
};

}  // namespace rex::ui
