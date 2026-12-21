# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

Elements is a lightweight C++ GUI library originally by Joel de Guzman (cycfi). This fork has been **ported from Cairo to ThorVG** for rendering, with pluggable text/glyph backends, and can also be built **without ThorVG** (`-DELEMENTS_USE_THORVG=OFF`).

**Current state:** Cairo 依存を完全除去。描画の組み方は 2 通り:

- **ThorVG 入り (ライブラリ単体の既定)**: 描画は ThorVG、テキスト描画は ThorVG (`tvg::Text`)、グリフレイアウトは FreeType + HarfBuzz 直結。
- **ThorVG 無し** (`ELEMENTS_USE_THORVG=OFF`): 図形と画像は自前の CPU ラスタ (`soft_raster`)、文字・グリフレイアウト・フォントはホストが差し込むバックエンド (`set_text_backend` / `set_glyph_layout_backend` / `set_font_backend`)。SVG はホストが登録する `vector_image_rasterizer` があるときだけ。詳細は下の «Dependencies» の «Building without ThorVG»。

どちらの組み方でも、GPU で描くホストは描画命令を `render_sink` で受け取れる (下の «Render Sink»)。ホスト層は Win32 と SDL3 の 2 系統。以下の «Rendering Pipeline» / «ThorVG-Specific Quirks» などは ThorVG 入りの組み方の話。

## Build Commands

```bash
# Configure (uses CMake presets)
make prebuild                    # or: cmake --preset x64-windows

# Build (default: Release)
make build                       # or: make build BUILD_TYPE=Debug

# SDL host build
cmake --preset x64-windows -DELEMENTS_HOST_UI_LIBRARY=sdl

# Clean
make clean
```

The build uses Ninja Multi-Config generator. Build output goes to the path defined in CMakePresets.json.

## Architecture

### Rendering Pipeline (ThorVG port)

The key architectural change from the original:

- **Original:** `cairo_t*` flows from host → `view::draw(cairo_t*)` → `canvas{cairo_t&}` → element tree
- **Ported:** Host creates pixel buffer (DIB section on Windows) → `canvas{uint32_t* buf, w, h, scale}` → `view::draw(canvas&)` → element tree → `canvas::flush()` → BitBlt to screen

ThorVG uses **deferred rendering**: shapes are accumulated via `_tvg_canvas->add()`, then rendered in batch by `flush()` which calls `update() → draw() → sync()`. The canvas destructor auto-flushes.

### Key Layers

- **Host layer** (`lib/host/windows/` or `lib/host/sdl/`): Platform window management, event handling, paint loop. Win32 uses DIB section, SDL uses `SDL_Texture`. Selected via `ELEMENTS_HOST_UI_LIBRARY` CMake option.
- **View** (`lib/src/view.cpp`, `lib/include/elements/view.hpp`): Bridges host and element tree. Manages layout, event dispatch, undo/redo, async tasks via ASIO.
- **Canvas** (`lib/src/support/canvas.cpp`): ThorVG-based 2D drawing API wrapping `tvg::SwCanvas`. Creates shapes per fill/stroke operation.
- **Text backend** (`lib/src/support/text_backend_tvg.cpp`): Text rendering via the `text_backend` interface. The only implementation uses `tvg::Text`.
- **Element tree** (`lib/src/element/`, `lib/include/elements/element/`): ~57 UI element implementations. Each element has `limits()`, `layout()`, `draw()`, `click()` etc.
- **Glyph layout backend** (`lib/src/support/glyph_layout_ft.cpp`): Text shaping / metrics via the `glyph_layout_backend` interface. The only implementation uses HarfBuzz + FreeType directly.
- **Support** (`lib/src/support/`): Font management (requires explicit `register_font()` — no auto-discovery), glyphs, pixmap, theme, text utilities.

### Scratch Context

Off-screen measurement uses `detail::scratch_context` (small 4×4 ThorVG canvas) instead of Cairo recording surfaces. Used by `view::set_limits()` and `with_context_do()`.

### Dependencies

- **ThorVG** (git submodule at `external/thorvg`, branch: `cmake` of `wtnbgo/thorvg`): Vector graphics engine. Built via `add_subdirectory()` so local edits to the FT loader can flow back to the fork. Built with `TVG_LOADER_FT=ON` (FreeType + HarfBuzz multilingual loader); `TVG_LOADER_TTF=OFF`. Spec: `external/thorvg/README_ft_text.md`. Initialize with `git submodule update --init --recursive external/thorvg`.
- **Building without ThorVG** (`-DELEMENTS_USE_THORVG=OFF`, macro of the same name, default 1): ThorVG is neither built nor linked. Shapes and images are drawn only by the built-in CPU rasterizer (`soft_raster`, the same code `canvas::soft_mode(true)` uses); fills it cannot draw are skipped. The canvas state and path use engine-neutral types (`vector_types.hpp`: `vg::matrix` / `vg::point` / `vg::path_command` / `vg::fill_rule`, laid out like ThorVG's so `detail/tvg_convert.hpp` converts at the ThorVG boundary). There is no built-in text renderer, glyph layout or font backend in this mode: the host must install `canvas::set_text_backend`, `set_glyph_layout_backend` and `set_font_backend` (until then empty placeholders draw nothing, `backend_slots.cpp`). Vector images load only through a `vector_image_rasterizer`. `-DELEMENTS_HOST_FONT_KEYS=ON` makes `register_font` hand its name to the font backend as a host key instead of reading bytes (always on with ThorVG's gw loader).
- **FreeType** (vcpkg): Font loading and metrics.
- **HarfBuzz** (vcpkg): Used by ThorVG's FT loader. Plus HarfBuzz 13.1.1 via FetchContent for `glyph_layout_ft.cpp` (ICU disabled).
- **SDL3** (FetchContent, release-3.4.0): Used for SDL host layer (`ELEMENTS_HOST_UI_LIBRARY=sdl`).
- **cycfi/infra**: Utility library, fetched via FetchContent.
- **In-tree task queue** (`support/task_queue.{hpp,cpp}`): Tiny `post` / `post_after` / `poll` queue driven from the UI thread (`view::poll`). Replaces the old ASIO dependency so platforms without `socketpair`/`eventfd` (e.g. Nintendo Switch) can build.

### Text Backend Interface

Text rendering goes through the `text_backend` interface (`text_backend.hpp`). The only implementation lives in `text_backend_tvg.cpp` and uses `tvg::Text`. The interface is kept (rather than calling `tvg::Text` directly from `canvas`) so a specialized backend can be reintroduced later for narrow use cases (e.g. a text editor) without touching call sites. Backends access canvas state via `canvas::get_state()`, `canvas::flush_shapes()`, `canvas::make_clip_shape()`, `canvas::tvg_canvas()`.

### Glyph Layout Interface

Text shaping and font metrics go through the `glyph_layout_backend` and `font_backend` interfaces (`glyph_utils.hpp`). The only implementation uses HarfBuzz `hb_shape()` + `FT_Face` metrics directly. `glyphs.cpp` and `font.cpp` access fonts only through these interfaces.

### Render Sink (drawing command hand-off)

A host that draws on the GPU can take the canvas's drawing commands instead of pixels: `canvas::set_render_sink(render_sink*)` (`support/render_sink.hpp`). Fills, strokes and clears go to the sink first, with the path, matrix, paint (solid RGBA or a device-space `soft_gradient`) and the device clip rectangle. Whatever the sink declines (returns `false`), and everything written through `canvas::begin_direct` (images, the host's text backend), is drawn by the CPU into a canvas-sized scratch image and handed over as a premultiplied bitmap (`draw_bitmap`) before the next command, so draw order holds and any picture reaches the sink. A sink therefore only needs `draw_bitmap` and `clear` to be correct; faster paths are optional. Works in soft mode only (always, without ThorVG). The scratch image is reused across canvases (a thread-local pool), so creating a canvas per frame does not allocate or zero-fill a screen-sized buffer. A sink may also take `draw_image(id, …)` for bitmaps whose pixels never change under a caller-chosen id (a host's text-run cache, via `canvas::draw_cached_image`), so it can keep them on the GPU and skip re-sending; returning `false` (the default) makes the caller draw them itself. elements_modal passes a sink through with `overlay_session::set_render_sink()` (then `render_to_buffer(_partial)` accepts a null pixel buffer). `soft_render_sink` draws into a pixel buffer and is the reference: `ELEMENTS_RENDER_SINK=soft` (paths through the sink) or `=bitmap` (everything through `draw_bitmap`) attaches one automatically, and both must stay pixel-identical to drawing without a sink.

### Block Text Interface (rectangle flow)

`master_glyphs::break_lines` is a width-greedy word wrap with no script awareness. A host that owns a full text engine usually has a better one *and* needs the two to agree — the same caption drawn by the host and by an Elements widget should break at the same places. So block layout goes through an injectable `block_text_backend` (`support/block_text.hpp`): the host calls `set_block_text_backend()`, and without one a built-in fallback uses Elements' own wrapping. The backend answers "where do the lines break, where does a `count` reveal cut, how tall is the block"; the glyph rendering stays on the normal `tvg::Text` path.

`block_text_box` (`element/block_text.hpp`, JSON `text_area` in elements_modal) is the widget on top of it: alignment, extra line spacing, base direction, and a cluster `count` limit for a typewriter reveal that never reflows (wrapping is resolved for the whole text before `count` applies). 吉里吉里Z injects a glyphware-backed implementation, so `text_area` and `Layer.drawShapedTextArea` wrap identically, 禁則 included. Spec: `docs/block-text.md`.

### ThorVG-Specific Quirks

- **Font name key**: ThorVG registers loaded fonts by filename stem (e.g., `"OpenSans-Regular"`), not by the font's internal family name. `canvas::font()` converts via `stem_from_path()`.
- **DPI compensation**: ThorVG internally applies 96/72 DPI factor to font metrics. `tvg_font_scale = 72.0f/96.0f` is applied to all `text->size()` calls to match Cairo's user-space convention.
- **pixmap scale convention**: Cairo uses `device_scale = 1/scale`, so `pixmap::size() = pixels * scale`, not `pixels / scale`.
- **Dirty region**: `EngineOption::None` is required to prevent ThorVG from clearing glyph regions with black.

### Keyboard Navigation

All interactive widgets are keyboard-operable (not just text boxes). Tab/Shift+Tab cycles focus (wraps at ends); Space/Enter activates buttons; arrows adjust the focused slider/dial/thumbwheel on their primary axis. `view::arrow_focus_navigation(true)` enables an opt-in 2D directional focus mode where unconsumed arrows move focus to the nearest widget in that direction (value adjustment wins over navigation). Initial focus can be set with `view::focus(element_ptr)` or the declarative `initial_focus(...)` wrapper from `<elements/element/focus.hpp>`. Spec: `docs/keyboard-navigation.md`. Reference example: `examples/key_driven/`.

### Gamepad Support (SDL3 host only)

Gamepad input piggybacks on the keyboard plumbing. Discrete buttons map to synthesized key events via a per-view binding table (`view::bind_pad_button`); defaults are A=Enter, B=Esc, X=Shift+Tab, Y=Tab. D-Pad and analog sticks feed an axis-mode machinery (`view::dpad_mode` / `left_stick_mode` / `right_stick_mode` / `trigger_mode`) where each axis group can be set to `focus` (threshold-triggered arrow synth with auto-repeat), `value` (continuous dispatch to focused widget via `element::pad_axis(info)`), `both` (value first, focus as fallback), or `disabled`. Shortcut registry (`view::bind_shortcut`) works uniformly for keys and pad buttons and is suppressed while a text-editing widget holds focus (override the `consumes_text()` virtual on element). The SDL3 host initializes `SDL_INIT_GAMEPAD`, auto-opens gamepads on `SDL_EVENT_GAMEPAD_ADDED`, and routes button/axis events to whichever view currently holds SDL input focus. Spec: `docs/gamepad-support.md`. Same example as keyboard: `examples/key_driven/`.

### Accessibility (screen readers)

Elements draws everything itself, so assistive technology gets a parallel semantic tree. Each element declares itself through `element::accessible(ctx, a11y::info&)` (role / name / value / state; the default exposes `text_reader` elements as labels and leaves everything else transparent) and handles AT actions in `element::a11y_perform()`. `view::a11y_snapshot()` walks the tree into a flat `a11y::snapshot`, and `view::poll()` pushes diffs to an `a11y::sink`. Declarative overrides live in `<elements/element/accessible.hpp>` (`a11y_label`, `a11y_role`, `a11y_id`, …). The core has no OS or AccessKit dependency; the OS adapter is `a11y::accesskit_host` (`-DELEMENTS_A11Y_ACCESSKIT=ON`, target `elements_a11y_accesskit`): one per native window, sources composed as z-ordered slots (a modal slot hides the ones below). Native windows use `attach_accesskit(view)`; embedding hosts that composite Elements into their own window use `attach` / `attach_sdl` and add one slot per overlay. iOS (VoiceOver) attaches to the SDL window's root view and must be re-pointed with `refresh_native_view()` when SDL swaps that view; Android (TalkBack) has no window handle: the host's View forwards `getAccessibilityNodeProvider` / `onHoverEvent` to the `android_*` methods on the Android UI thread (docs §3.2.3). elements_modal's JSON takes an `"a11y"` key per widget plus automatic derivation. Edit fields expose their text as per-line `a11y::text_run`s plus a `text_selection` (caret), so screen readers read by character / word / line and follow the caret (UIA TextPattern / AT-SPI Text / AX). Spec and status: `docs/accessibility.md`. Headless tests: `test/a11y_tree_test.cpp`, `test/modal_a11y_test.cpp` (`-DELEMENTS_BUILD_TESTS=ON`).

### Multilingual Text (FT loader)

The FT loader gives per-codepoint fallback (load order = priority), HarfBuzz shaping, mixed-UPM normalization, and BCP47 locale tags. Plumbing:
- `canvas_state::text_locale` carries a BCP47 tag (e.g. `"ja-JP"`, `"zh-TW"`). Saved/restored by `canvas::save()/restore()`.
- `canvas::text_locale(string)` setter; `text_backend_tvg.cpp` calls `tvg::Text::locale()` in fill/stroke/measure paths when non-empty.
- `default_label_styler::get_text_locale()` virtual; `label_styler_with_locale` + `label::locale("ja-JP")` chainable builder.
- Color emoji (sbix/CBDT/COLRv1) is intentionally out of scope. Monochrome emoji (e.g. Noto Emoji) works via outline extraction.
- Reference example: `examples/multilingual_text/`.

### Known Remaining Issues

- `glyphs::for_each()` has O(n²) byte offset recalculation
- No system font discovery (e.g., "Segoe UI Symbol"); `load_fonts_from_directory()` scans `resources/` at startup

## Code Conventions

- **No client/project-identifying information anywhere in this repository.** This is a
  general-purpose library: product names, client names, and issue keys (`ABCD-123` style)
  must not appear in source, **comments**, docs, file names, **commit messages**, branch
  names, or tags. Explaining *why* a change exists is encouraged — generalize it and let
  the description of the symptom stand on its own.
- C++20 standard required
- Namespace: `cycfi::elements`
- MSVC builds use `/utf-8` and `/Zc:__cplusplus`
- Windows defines: `WIN32_LEAN_AND_MEAN`, `NOMINMAX`, `_UNICODE`, `ELEMENTS_HOST_UI_LIBRARY_WIN32` (or `ELEMENTS_HOST_UI_LIBRARY_SDL`)
- Example apps use `ElementsConfigApp.cmake` — set `ELEMENTS_APP_PROJECT`, `ELEMENTS_APP_SOURCES`, then `include(ElementsConfigApp)`
- Host UI library: `ELEMENTS_HOST_UI_LIBRARY` CMake option (`win32` default, or `sdl`)
