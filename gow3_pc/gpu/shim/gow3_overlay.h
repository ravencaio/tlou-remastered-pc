// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: in-game settings menu (Dear ImGui), drawn by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or R3+L2 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in gow3_settings.h.

#pragma once

#include <string>
#include <vector>
#include "common/types.h"
#include "gow3_png.h"
#include "video_core/renderer_vulkan/vk_common.h"

union SDL_Event;
struct SDL_Window;

namespace Vulkan {
class Instance;
}

namespace Gow3Overlay {

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Start-up loading screen (pipeline cache warm-up): `total` 0 shows no count.
void SetLoading(bool active, u32 done, u32 total);
/// The loading screen's title (null: the shader cache's).
void SetLoadingTitle(const char* title);
/// The line under its bar (present thread; empty: the usual one). While one is set, the loading
/// can be skipped: LoadingSkipped tells whether Esc or the controller's Circle / B was pressed.
void SetLoadingNote(std::string note);
bool LoadingSkipped();
/// Background cache warm-up: a small corner note while the game runs; `total` 0 hides it.
void SetBackgroundLoading(u32 done, u32 total);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);

/// The menu is open or a text entry is shown: the game's input is held neutral.
bool CapturesInput();
/// Any thread (the game's Options > PC SETTINGS page): the menu opens on the next presented frame.
void RequestOpen();
/// The game's save list page (src/runtime_menu_saves.c): its rows' pictures (empty: none), and the
/// row whose picture is drawn where the game's Chapters page has its own (-1: none; any thread).
void SetPreviewPictures(std::vector<Gow3Png::Image> pictures);
void ShowPreview(int index);

/// Window thread: the game's text dialog (sceImeDialog). Shown as a box on screen until
/// `active` is false; typing goes to the window (sdl_window), the box only displays it.
void SetTextEntry(bool active, const std::string& prompt, const std::string& text);

/// The game's save list: shown until the player chooses (arrows/D-pad, Enter/Cross) or
/// cancels (Esc/Circle). `pictures`: one per item (empty = none), drawn beside its text.
/// PollChoice: -1 while open, -2 cancelled, <= -3 the player deleted entry -3 - result (Triangle /
/// Y or Delete twice; only entries from `deletable_from` on, -1: none), else the chosen index.
void BeginChoice(const std::string& title, const std::vector<std::string>& items,
                 std::vector<Gow3Png::Image> pictures, int focus, int deletable_from = -1);
int PollChoice();

/// A trophy popup (gow3_trophies.cpp): at the top right for a few seconds, one after another.
/// `text` may hold a second line after a newline.
void ShowTrophy(Gow3Png::Image picture, const std::string& title, const std::string& text);

} // namespace Gow3Overlay
