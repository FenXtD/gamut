// SPDX-License-Identifier: Apache-2.0
#include "gamut/ui/style.hpp"
#include "gamut/ui/ui.hpp"

namespace gamut::ui {

void apply_gamut_theme(ImGuiStyle& style) {
    using namespace tokens;
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = kRadius;
    style.ChildRounding = kRadius;
    style.FrameRounding = kRadius;
    style.GrabRounding = kRadiusSmall;
    style.TabRounding = kRadius;
    style.PopupRounding = kRadius;
    style.ScrollbarRounding = kRadiusLarge;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.WindowPadding = ImVec2(kSpace3, kSpace3);
    style.FramePadding = ImVec2(kSpace3, kSpace2 + 1.0f);
    style.CellPadding = ImVec2(kSpace3 - 2.0f, kSpace2 - 1.0f);
    style.ItemSpacing = ImVec2(kSpace3, kSpace3 - 2.0f);
    style.ItemInnerSpacing = ImVec2(kSpace3 - 2.0f, kSpace2);
    style.IndentSpacing = kSpace5;
    style.ScrollbarSize = kSpace4 + 1.0f;
    style.GrabMinSize = kSpace4;
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    style.SeparatorTextBorderSize = 1.0f;
    style.SeparatorTextPadding = ImVec2(kSpace3, kSpace1);
    style.DockingSeparatorSize = 2.0f;
    style.DockingNodeHasCloseButton = false; // each tab has its own x; one per node was redundant
    // Tab close buttons appear on hover only (Unreal, VS Code): a permanent x on every selected
    // tab made each panel header read "Name x" and drew the eye to the one destructive control.
    style.TabCloseButtonMinWidthSelected = 0.0f;
    style.TabCloseButtonMinWidthUnselected = 0.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = kText;
    // ImGui's "disabled" text is mostly captions and hints (TextDisabled()); disabled controls are
    // dimmed through BeginDisabled's alpha instead, so this is the readable hint tone.
    c[ImGuiCol_TextDisabled] = kTextHint;
    c[ImGuiCol_WindowBg] = kSurfacePanel;
    c[ImGuiCol_ChildBg] = with_alpha(kSurfacePanel, 0.0f);
    c[ImGuiCol_PopupBg] = kSurfacePopup;
    c[ImGuiCol_Border] = kBorder;
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = kSurfaceRaised;
    c[ImGuiCol_FrameBgHovered] = kSurfaceHover;
    c[ImGuiCol_FrameBgActive] = kSurfaceActive;
    c[ImGuiCol_TitleBg] = kSurfaceBase;
    c[ImGuiCol_TitleBgActive] = kSurfaceBase;
    c[ImGuiCol_TitleBgCollapsed] = kSurfaceBase;
    c[ImGuiCol_MenuBarBg] = kSurfaceBase;
    c[ImGuiCol_ScrollbarBg] = with_alpha(kSurfaceBase, 0.0f);
    c[ImGuiCol_ScrollbarGrab] = kSurfaceHover;
    c[ImGuiCol_ScrollbarGrabHovered] = kSurfaceActive;
    c[ImGuiCol_ScrollbarGrabActive] = kTextDisabled;
    // Value marks are neutral; amber stays for actions, focus and selection (ADR-1141).
    c[ImGuiCol_CheckMark] = kText;
    c[ImGuiCol_SliderGrab] = kTextMuted;
    c[ImGuiCol_SliderGrabActive] = kAccent;
    c[ImGuiCol_Button] = kSurfaceRaised;
    c[ImGuiCol_ButtonHovered] = kSurfaceHover;
    c[ImGuiCol_ButtonActive] = kSurfaceActive;
    // Neutral section headers; lists that show a selection push kAccentSubtle themselves.
    c[ImGuiCol_Header] = kSurfaceRaised;
    c[ImGuiCol_HeaderHovered] = kSurfaceHover;
    c[ImGuiCol_HeaderActive] = kSelection;
    c[ImGuiCol_Separator] = kBorder;
    c[ImGuiCol_SeparatorHovered] = kAccentSoft;
    c[ImGuiCol_SeparatorActive] = kAccent;
    c[ImGuiCol_ResizeGrip] = with_alpha(kTextDisabled, 0.2f);
    c[ImGuiCol_ResizeGripHovered] = kAccentSoft;
    c[ImGuiCol_ResizeGripActive] = kAccent;
    c[ImGuiCol_InputTextCursor] = kText;
    c[ImGuiCol_Tab] = kSurfaceBase;
    c[ImGuiCol_TabHovered] = kSurfaceHover;
    c[ImGuiCol_TabSelected] = kSurfacePanel;
    c[ImGuiCol_TabSelectedOverline] = kAccent;
    c[ImGuiCol_TabDimmed] = kSurfaceBase;
    c[ImGuiCol_TabDimmedSelected] = kSurfacePanel;
    c[ImGuiCol_TabDimmedSelectedOverline] = with_alpha(kAccent, 0.0f);
    c[ImGuiCol_DockingPreview] = kAccentSoft;
    c[ImGuiCol_DockingEmptyBg] = kSurfaceBase;
    c[ImGuiCol_PlotLines] = kInfo;
    c[ImGuiCol_PlotHistogram] = kInfo;
    c[ImGuiCol_TableHeaderBg] = kSurfaceRaised;
    c[ImGuiCol_TableBorderStrong] = kBorder;
    c[ImGuiCol_TableBorderLight] = with_alpha(kBorder, 0.6f);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    c[ImGuiCol_TextLink] = kInfo;
    c[ImGuiCol_TextSelectedBg] = with_alpha(kAccent, 0.35f);
    c[ImGuiCol_DragDropTarget] = kAccent;
    c[ImGuiCol_NavCursor] = kFocusRing;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
}

} // namespace gamut::ui
