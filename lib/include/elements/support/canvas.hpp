/*=============================================================================
   Copyright (c) 2016-2023 Joel de Guzman

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_CANVAS_MAY_3_2016)
#define ELEMENTS_CANVAS_MAY_3_2016

#include <elements/support/color.hpp>
#include <elements/support/rect.hpp>
#include <elements/support/circle.hpp>
#include <elements/support/pixmap.hpp>
#include <elements/support/font.hpp>
#include <infra/filesystem.hpp>

#include <elements/support/text_backend.hpp>
#include <elements/support/vector_types.hpp>
#if ELEMENTS_USE_THORVG
#include <thorvg.h>
#endif

#include <vector>
#include <functional>
#include <stack>
#include <cmath>
#include <cassert>
#include <variant>
#include <memory>

namespace cycfi { namespace elements
{
   namespace detail { struct soft_target; struct soft_rect; struct soft_gradient; }
   class render_sink;

   class canvas
   {
   public:

      explicit          canvas(uint32_t* buf, uint32_t w, uint32_t h, float scale = 1.0f);
                        canvas(canvas&& rhs);
                        ~canvas();

                        canvas(canvas const& rhs) = delete;
      canvas&           operator=(canvas const& rhs) = delete;

      // Text rendering backend (plugin)
      static void       set_text_backend(std::shared_ptr<elements::text_backend> b);
      static std::shared_ptr<elements::text_backend> get_text_backend();

#if ELEMENTS_USE_THORVG
      // Access to underlying ThorVG canvas (for advanced use)
      tvg::Canvas&      tvg_canvas() const;
#endif

      // Restrict rasterization to the given device-pixel rectangle for the
      // whole canvas (ThorVG Canvas::viewport). Unlike clip(), this costs
      // nothing per shape — it narrows the raster region itself, so it is the
      // right tool for partial redraw (an offscreen host that keeps the
      // previous frame in its buffer and re-renders only a dirty rectangle).
      // Must be called before anything is drawn on this canvas.
      void              viewport(int x, int y, int w, int h);

      // 描画先の矩形 [x0, x1) x [y0, y1) (device px) をゼロでクリアする。soft モードでは
      // 最初に書くときまで遅らせ、最初の描画が単色の軸に沿った矩形 (背景) ならクリアと
      // 塗りを 1 回の書き込みにまとめる。soft モードでなければその場でクリアする。
      // 何も描かなくても canvas を捨てるときにはクリア済みになる。
      void              defer_clear(int x0, int y0, int x1, int y1);

      // Finalize rendering (must call at end of frame)
      void              flush();

      // Access for text backends
      void              flush_shapes();

      // 図形と画像を ThorVG を通さず CPU で直接塗るモード (試作、既定は無効)。
      // 単色・線形グラデーションの塗りと線、画像が対象で、それ以外は従来どおり ThorVG。
      // soft_mode(bool) で切り替える。一度も呼ばれなければ環境変数
      // ELEMENTS_RASTER=soft のときだけ有効。描画を始める前に設定すること。
      static bool       soft_mode();
      static void       soft_mode(bool on);

      // 描画命令の受け口 (render_sink.hpp) を差し込む。描き始める前に設定し、受け口は
      // canvas より長く生きること。null で外す。soft モード (ThorVG 無しのビルドでは常に) で
      // だけ働く。差し込むと画素バッファ (コンストラクタの buf) は使わないので null でよい。
      // 環境変数 ELEMENTS_RENDER_SINK=soft / bitmap を付けると、buf へ描く確認用の受け口
      // (soft_render_sink。bitmap は図形も全部画像の経路) が自動で付く
      void              set_render_sink(elements::render_sink* s);
      elements::render_sink* get_render_sink() const { return _sink; }

      // 中身の変わらない画像 (前乗算 ARGB) を device の (x, y) に重ねる。受け口があれば
      // render_sink::draw_image へ渡し (id の意味はそちら)、受け口が受け取れば true。
      // 受け口が無い・受け取らないときは false で、呼び出し側は begin_direct で自分で描く。
      // クリップ (canvas の切り抜き・viewport) は受け口へ渡す clip に入る
      bool              draw_cached_image(std::uint64_t id, std::uint32_t const* pixels, int w, int h,
                                          int stride, int x, int y, std::uint8_t alpha = 255);

      // 直接塗る描画先 (画素・大きさ・書いてよい矩形) を得る。soft モードでなければ false。
      // 保留中の ThorVG の描画と重なりうるときはそれを先に済ませるので、描画順は呼んだ順の
      // まま。bounds (これから塗る device 矩形) を渡すと、重ならないときは済ませずに続ける。
      // take_clear = true なら、遅らせたクリアを済ませずに out.zero で渡す (受け取った側が
      // その範囲のクリアを必ず済ませる。単色の fill だけが使う)。
      // 受け口があるときは、作業用の画像 (透明で初期化済み) を描画先として返し、書いた
      // 中身は canvas の次の描画 (か flush) の前に受け口の draw_bitmap へ渡る。書いてよい
      // 矩形は bounds の内側に狭まるので、bounds の外へは書かないこと
      bool              begin_direct(detail::soft_target& out, detail::soft_rect const* bounds = nullptr,
                                     bool take_clear = false);

      // 今の塗り (stroke = false) または線 (true) のスタイルがグラデーションなら、device 画素で
      // 引ける形 (全体の不透明度込み) にして true。単色や空のときは false。文字など、図形以外を
      // 直接塗る側がグラデーションを掛けるのに使う。
      bool              soft_gradient_style(bool stroke, detail::soft_gradient& g) const;

      // Add a paint to the current batch and mark it pending, so it is drawn
      // by the next flush together with the shapes around it (draw order =
      // add order). A text backend should use this instead of running its own
      // add/update/draw/sync/remove cycle: one ThorVG cycle per frame is far
      // cheaper than one per text run.
#if ELEMENTS_USE_THORVG
      void              add_pending(tvg::Paint* paint);
#endif

      // Counter bumped on every flush, of any canvas. A backend that keeps
      // paints alive across frames (a rasterized text-run cache) uses it to
      // tell "already handed to a canvas in this batch" from "free to re-use":
      // the same paint must not be added twice before a flush.
      // It is process-wide on purpose — a fresh canvas is built for every
      // frame, so a per-canvas counter would restart at zero each time and
      // never signal that the previous batch had been drawn.
      static std::uint64_t flush_generation() { return _flush_gen; }

#if ELEMENTS_USE_THORVG
      tvg::Shape*       make_clip_shape() const;
#endif
      struct canvas_state;
      canvas_state const& get_state() const;
      static vg::matrix multiply(vg::matrix const& a, vg::matrix const& b);

      ///////////////////////////////////////////////////////////////////////////////////
      // Transforms
      void              translate(point p);
      void              rotate(float rad);
      void              scale(point p);
      void              skew(float sx, float sy);
      point             device_to_user(point p) const;
      point             user_to_device(point p) const;

      ///////////////////////////////////////////////////////////////////////////////////
      // Paths
      void              begin_path();
      void              close_path();
      void              fill();
      void              fill_preserve();
      void              stroke();
      void              stroke_preserve();
      void              clip();
      elements::rect    clip_extent() const;
      bool              hit_test(point p) const;
      elements::rect    fill_extent() const;

      void              move_to(point p);
      void              line_to(point p);
      void              arc_to(point p1, point p2, float radius);
      void              arc(
                           point p, float radius,
                           float start_angle, float end_angle,
                           bool ccw = false
                        );

                        [[deprecated("Use add_rect(r) instead following artist API.")]]
      void              rect(elements::rect r);
      void              add_rect(elements::rect r);

                        [[deprecated("Use round_rect(r, radius) instead following artist API.")]]
      void              round_rect(elements::rect r, float radius);
      void              add_round_rect(elements::rect r, float radius);

                        [[deprecated("Use circle(c) instead following artist API.")]]
      void              circle(elements::circle c);
      void              add_circle(elements::circle c);

      ///////////////////////////////////////////////////////////////////////////////////
      // Styles
      void              fill_style(color c);
      void              stroke_style(color c);
      void              line_width(float w);

      ///////////////////////////////////////////////////////////////////////////////////
      // Gradients
      struct color_stop
      {
         float             offset;
         elements::color   color;
      };

      struct linear_gradient
      {
         point start = {};
         point end = {};

         void  add_color_stop(color_stop cs);
         std::vector<color_stop> space = {};
      };

      struct radial_gradient
      {
         point c1 = {};
         float c1_radius = {};
         point c2 = c1;
         float c2_radius = c1_radius;

         void  add_color_stop(color_stop cs);
         std::vector<color_stop> space = {};
      };

      void              fill_style(linear_gradient const& gr);
      void              fill_style(radial_gradient const& gr);

      enum fill_rule_enum
      {
         fill_winding,
         fill_odd_even
      };

      void              fill_rule(fill_rule_enum rule);

      ///////////////////////////////////////////////////////////////////////////////////
      // Rectangles
      void              fill_rect(elements::rect r);
      void              fill_round_rect(elements::rect r, float radius);
      void              stroke_rect(elements::rect r);
      void              stroke_round_rect(elements::rect r, float radius);

      ///////////////////////////////////////////////////////////////////////////////////
      // Font
      void              font(elements::font const& font_);
      void              font(elements::font const& font_, float size);
      void              font_size(float size);

      // BCP47 locale tag (e.g. "ja-JP", "zh-TW"). Pass empty string to clear.
      // Used by the FT text loader for HarfBuzz language-sensitive glyph
      // selection (locl GSUB feature). Other backends silently ignore.
      void              text_locale(std::string locale);

      // Letter spacing (tracking) as a scale factor on each glyph advance
      // (1.0 = normal, <1 tighter, >1 looser). See canvas_state::letter_spacing.
      void              letter_spacing(float scale);

      ///////////////////////////////////////////////////////////////////////////////////
      // Text
      enum text_alignment
      {
         // Horizontal align
         left     = 0,        // Default, align text horizontally to left.
         center   = 1,        // Align text horizontally to center.
         right    = 2,        // Align text horizontally to right.

         // Vertical align
         baseline = 4,        // Default, align text vertically to baseline.
         top      = 8,        // Align text vertically to top.
         middle   = 12,       // Align text vertically to middle.
         bottom   = 16        // Align text vertically to bottom.
      };

      // Text metrics — defined in text_backend.hpp
      using text_metrics = elements::text_metrics;
      using font_metrics = elements::font_metrics;

                        [[deprecated("Use fill_text(utf8, p) instead following artist API.")]]
      void              fill_text(point p, char const* utf8);
      void              fill_text(std::string_view utf8, point p);

                        [[deprecated("Use fill_text(utf8, p) instead following artist API.")]]
      void              stroke_text(point p, char const* utf8);
      void              stroke_text(std::string_view utf8, point p);

      text_metrics      measure_text(char const* utf8);
      void              text_align(int align);

      font_metrics      measure_font();

      ///////////////////////////////////////////////////////////////////////////////////
      // Pixmaps

      void              draw(pixmap const& pm, elements::rect src, elements::rect dest);
      void              draw(pixmap const& pm, elements::rect dest);
      void              draw(pixmap const& pm, point pos);

      ///////////////////////////////////////////////////////////////////////////////////
      // States
      class state
      {
      public:
                        state(canvas& cnv_);
                        state(state&& rhs) noexcept;
                        state(state const&) = delete;
                        ~state();

         state&         operator=(state const&) = delete;
         state&         operator=(state&& rhs) noexcept;

      private:

         canvas* cnv;
      };

      state             new_state()   {return state{ *this}; }
      void              save();
      void              restore();

      ///////////////////////////////////////////////////////////////////////////////////
      // Global alpha (group opacity)
      //
      // 0..1 の係数で、 アクティブな間に描画される fill / stroke / text / image の
      // 不透明度に乗算される。 state スタックで save/restore される。 オフスクリーン
      // 合成なしに要素単位のフェード (opacity) を行うために使う (重なり部分の厳密な
      // 合成ではなく、 各シェイプ独立の alpha 乗算)。
      float             global_alpha() const;
      void              global_alpha(float a);

      // Device pixels per logical unit (the scale given at construction).
      // Needed by callers that rasterize a sub-tree into an offscreen pixmap
      // and want it at the same resolution as the screen.
      float             scale() const { return _scale; }

      ///////////////////////////////////////////////////////////////////////////////////
      // Types used by text backends (public for plugin access)

      struct gradient_data
      {
         bool is_linear; // true = linear, false = radial
         // linear
         point start, end;
         // radial
         point c1, c2;
         float c1_radius, c2_radius;
         // color stops
         std::vector<color_stop> stops;
      };

      using style_variant = std::variant<color, gradient_data>;

      struct clip_data
      {
         std::vector<vg::path_command> cmds;
         std::vector<vg::point>       pts;
         vg::matrix                   transform;
         vg::fill_rule                 rule = vg::fill_rule::NonZero;
      };

      struct canvas_state
      {
         style_variant      fill_style_data{colors::black};
         style_variant      stroke_style_data{colors::black};
         float              line_width_val = 1.0f;
         int                align          = 0;
         vg::fill_rule      fill_rule_val  = vg::fill_rule::NonZero;
         vg::matrix        matrix;
         std::shared_ptr<clip_data> clip;

         // Font state
         std::string        font_family;
         std::string        font_file;
         float              font_size = 12;

         // BCP47 locale tag for HarfBuzz language-sensitive shaping
         // (e.g. "ja-JP", "zh-CN", "zh-TW"). Empty = no locale hint.
         // Honored by FT loader builds (TVG_LOADER_FT=ON); ignored otherwise.
         std::string        text_locale;

         // Letter spacing (tracking) as a scale factor on each glyph's advance
         // width (ThorVG Text::spacing convention). 1.0 = normal. Source formats
         // with additive tracking (PSD: 1/1000 em) map to 1 + tracking/1000,
         // which is exact for full-width (advance≈em) glyphs. See
         // canvas::letter_spacing().
         float              letter_spacing = 1.0f;

         // Group opacity (0..1) multiplied into fill/stroke/text/image alpha.
         // Default 1 (opaque). See canvas::global_alpha().
         float              global_alpha = 1.0f;
      };

   private:

      friend class glyphs;

      void              apply_fill_style();
      void              apply_stroke_style();

#if ELEMENTS_USE_THORVG
      // Create a ThorVG Shape from current accumulated path
      tvg::Shape*       make_shape() const;

      // Apply current matrix to a paint
      void              apply_transform(tvg::Paint* paint) const;
#endif

      // Matrix helpers (multiply is public, others are internal)
      static vg::matrix invert(vg::matrix const& m);
      static point       transform_point(vg::matrix const& m, point p);
      static vg::matrix identity();

#if ELEMENTS_USE_THORVG
      // Apply style to shape fill
      void              apply_fill_to_shape(tvg::Shape* shape) const;
      // Apply style to shape stroke
      void              apply_stroke_to_shape(tvg::Shape* shape) const;

      // ThorVG canvas
      tvg::SwCanvas*                _tvg_canvas = nullptr;
#endif
      uint32_t*                     _buffer;
      uint32_t                      _width;
      uint32_t                      _height;
      float                         _scale;

      // Path accumulation
      std::vector<vg::path_command> _path_cmds;
      std::vector<vg::point>       _path_pts;

      // Current subpath start (for close_path)
      vg::point                    _subpath_start = {0, 0};
      vg::point                    _current_pt = {0, 0};

      // State
      canvas_state                  _state;
      std::stack<canvas_state>      _state_stack;

      // Initial matrix (includes DPI scale)
      vg::matrix                   _initial_matrix;
      vg::matrix                   _inv_initial;

      // Track whether shapes have been added since last flush
      bool                          _has_pending = false;

      // 保留中の ThorVG の描画が塗りうる device 範囲 (soft モードで flush を省くため)
      bool                          _pending_unbounded = false;
      float                         _pend_x0 = 0, _pend_y0 = 0, _pend_x1 = 0, _pend_y1 = 0;
      bool                          _pend_any = false;
      void                          note_pending(float x0, float y0, float x1, float y1);

      // viewport (部分再描画の範囲)。_vp_w < 0 は全面
      int                           _vp_x = 0, _vp_y = 0, _vp_w = -1, _vp_h = -1;
      // 遅らせたクリア (defer_clear)
      int                           _clr_x0 = 0, _clr_y0 = 0, _clr_x1 = 0, _clr_y1 = 0;
      bool                          _clr_pending = false;
      void                          resolve_clear();
      bool                          soft_draw(bool stroke);
      void                          device_clip(int& x0, int& y0, int& x1, int& y1) const;

      // 描画命令の受け口 (set_render_sink)
      elements::render_sink*        _sink = nullptr;
      std::unique_ptr<elements::render_sink> _own_sink;   // 環境変数で付けた確認用
      // 受け口へ画像で渡す作業領域 (canvas と同じ大きさ。使った範囲だけ初期化する)
      std::vector<std::uint32_t>    _scratch;
      int                           _scr_x0 = 0, _scr_y0 = 0, _scr_x1 = 0, _scr_y1 = 0;
      bool                          _scr_any = false;
      void                          commit_scratch();
      bool                          draw_picture_direct(pixmap const& pm, elements::rect src, elements::rect dest);
      static std::uint64_t          _flush_gen;

      // Text backend (static, shared across all canvas instances)
      static std::shared_ptr<elements::text_backend> _text_backend;
   };
}}

#include <elements/support/detail/canvas_impl.hpp>
#endif
