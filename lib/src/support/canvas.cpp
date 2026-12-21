/*=============================================================================
   Copyright (c) 2016-2023 Joel de Guzman

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#include <elements/support/canvas.hpp>
#include <elements/support/detail/soft_raster.hpp>
#include <elements/support/render_sink.hpp>
#if ELEMENTS_USE_THORVG
#include <elements/support/detail/tvg_convert.hpp>
#endif
#include <cstdlib>
#include <algorithm>
#include <cstdint>
#include <vector>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace cycfi { namespace elements
{
   // Default text backend (ThorVG). Can be replaced via set_text_backend().
   std::shared_ptr<elements::text_backend> canvas::_text_backend;

   // Process-wide flush counter (see canvas::flush_generation).
   std::uint64_t canvas::_flush_gen = 0;

   namespace
   {
      // 0〜1 の色成分を 8bit へ。color::level() などで 1 を超えた値や負の値が来ても
      // 範囲外の float→uint8_t 変換 (未定義動作。実際には値が回り込んで色が化ける) にしない
      inline uint8_t to_u8(float v)
      {
         return uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
      }
   }

   void canvas::set_text_backend(std::shared_ptr<elements::text_backend> b)
   {
      _text_backend = std::move(b);
   }

   std::shared_ptr<elements::text_backend> canvas::get_text_backend()
   {
      if (!_text_backend)
      {
#if ELEMENTS_USE_THORVG
         _text_backend = create_tvg_text_backend();
#else
         // ThorVG 無しのビルドには既定の文字の描き手が無い。ホストが差し込むまでは
         // 何も描かない空の実装 (寸法は文字の大きさから大まかに出す)
         struct null_text_backend : text_backend
         {
            void fill_text(canvas&, std::string_view, point) override {}
            void stroke_text(canvas&, std::string_view, point) override {}
            text_metrics measure_text(canvas& cnv, char const*) override
            {
               const float sz = cnv.get_state().font_size;
               return {sz * 0.8f, sz * 0.2f, 0.0f, {0.0f, sz}};
            }
            font_metrics measure_font(canvas& cnv) override
            {
               const float sz = cnv.get_state().font_size;
               return {sz * 0.8f, sz * 0.2f, sz, 0.0f};
            }
         };
         _text_backend = std::make_shared<null_text_backend>();
#endif
      }
      return _text_backend;
   }

   ///////////////////////////////////////////////////////////////////////////
   // Matrix helpers
   ///////////////////////////////////////////////////////////////////////////
   vg::matrix canvas::identity()
   {
      return {1, 0, 0, 0, 1, 0, 0, 0, 1};
   }

   vg::matrix canvas::multiply(vg::matrix const& a, vg::matrix const& b)
   {
      return {
         a.e11*b.e11 + a.e12*b.e21 + a.e13*b.e31,
         a.e11*b.e12 + a.e12*b.e22 + a.e13*b.e32,
         a.e11*b.e13 + a.e12*b.e23 + a.e13*b.e33,

         a.e21*b.e11 + a.e22*b.e21 + a.e23*b.e31,
         a.e21*b.e12 + a.e22*b.e22 + a.e23*b.e32,
         a.e21*b.e13 + a.e22*b.e23 + a.e23*b.e33,

         a.e31*b.e11 + a.e32*b.e21 + a.e33*b.e31,
         a.e31*b.e12 + a.e32*b.e22 + a.e33*b.e32,
         a.e31*b.e13 + a.e32*b.e23 + a.e33*b.e33
      };
   }

   vg::matrix canvas::invert(vg::matrix const& m)
   {
      float det = m.e11*(m.e22*m.e33 - m.e23*m.e32)
                - m.e12*(m.e21*m.e33 - m.e23*m.e31)
                + m.e13*(m.e21*m.e32 - m.e22*m.e31);

      if (std::abs(det) < 1e-10f)
         return identity();

      float inv_det = 1.0f / det;
      return {
         (m.e22*m.e33 - m.e23*m.e32) * inv_det,
         (m.e13*m.e32 - m.e12*m.e33) * inv_det,
         (m.e12*m.e23 - m.e13*m.e22) * inv_det,

         (m.e23*m.e31 - m.e21*m.e33) * inv_det,
         (m.e11*m.e33 - m.e13*m.e31) * inv_det,
         (m.e13*m.e21 - m.e11*m.e23) * inv_det,

         (m.e21*m.e32 - m.e22*m.e31) * inv_det,
         (m.e12*m.e31 - m.e11*m.e32) * inv_det,
         (m.e11*m.e22 - m.e12*m.e21) * inv_det
      };
   }

   point canvas::transform_point(vg::matrix const& m, point p)
   {
      return {
         m.e11*p.x + m.e12*p.y + m.e13,
         m.e21*p.x + m.e22*p.y + m.e23
      };
   }

   ///////////////////////////////////////////////////////////////////////////
   // Constructor / Destructor
   ///////////////////////////////////////////////////////////////////////////
   canvas::canvas(uint32_t* buf, uint32_t w, uint32_t h, float scale_)
    : _buffer(buf)
    , _width(w)
    , _height(h)
    , _scale(scale_)
   {
      // EngineOption::None disables dirty region optimization.
      // Default mode clears changed regions with 0x00000000 before redraw,
      // causing black backgrounds around text glyphs.
#if ELEMENTS_USE_THORVG
      _tvg_canvas = tvg::SwCanvas::gen(tvg::EngineOption::None);
      _tvg_canvas->target(buf, w, w, h, tvg::ColorSpace::ARGB8888);
#endif

      _initial_matrix = {scale_, 0, 0, 0, scale_, 0, 0, 0, 1};
      _inv_initial = invert(_initial_matrix);
      _state.matrix = _initial_matrix;

      // 確認用: 環境変数 ELEMENTS_RENDER_SINK=soft / bitmap で、buf へ描く受け口を付ける
      // (測るだけの小さな canvas には付けない)
      static int sink_env = -1;   // 0 = 無し / 1 = soft / 2 = bitmap
      if (sink_env < 0)
      {
#if defined(__ORBIS__) || defined(__PROSPERO__)
         const char* v = nullptr;   // 環境変数の無い SDK
#else
         const char* v = std::getenv("ELEMENTS_RENDER_SINK");
#endif
         sink_env = !v ? 0 : std::strcmp(v, "soft") == 0 ? 1 : std::strcmp(v, "bitmap") == 0 ? 2 : 0;
      }
      if (sink_env && buf && std::size_t(w) * h > 16)
      {
         _own_sink = std::make_unique<soft_render_sink>(buf, int(w), int(h), int(w), sink_env == 1);
         _sink = _own_sink.get();
      }
   }

   canvas::canvas(canvas&& rhs)
    :
#if ELEMENTS_USE_THORVG
      _tvg_canvas(rhs._tvg_canvas),
#endif
      _buffer(rhs._buffer)
    , _width(rhs._width)
    , _height(rhs._height)
    , _scale(rhs._scale)
    , _path_cmds(std::move(rhs._path_cmds))
    , _path_pts(std::move(rhs._path_pts))
    , _state(std::move(rhs._state))
    , _initial_matrix(rhs._initial_matrix)
    , _inv_initial(rhs._inv_initial)
    , _sink(rhs._sink)
    , _own_sink(std::move(rhs._own_sink))
    , _scratch(std::move(rhs._scratch))
    , _scr_x0(rhs._scr_x0), _scr_y0(rhs._scr_y0), _scr_x1(rhs._scr_x1), _scr_y1(rhs._scr_y1)
    , _scr_any(rhs._scr_any)
   {
      rhs._sink = nullptr;
      rhs._scr_any = false;
#if ELEMENTS_USE_THORVG
      rhs._tvg_canvas = nullptr;
#else
      rhs._buffer = nullptr;
#endif
   }

   namespace
   {
      // 受け口へ渡す作業用の画像は canvas ごとに作り直さず使い回す (画面の大きさの
      // 確保と 0 埋めはフレームごとには重い)。中身は begin_direct が書く範囲だけ消す
      thread_local std::vector<std::uint32_t> scratch_pool;
   }

   canvas::~canvas()
   {
      commit_scratch();
      if (_scratch.size() > scratch_pool.size())
         scratch_pool.swap(_scratch);
      resolve_clear();
#if ELEMENTS_USE_THORVG
      if (_tvg_canvas)
      {
         flush();
         delete _tvg_canvas;
      }
#endif
   }

   ///////////////////////////////////////////////////////////////////////////
   // Viewport (partial redraw)
   ///////////////////////////////////////////////////////////////////////////
   void canvas::viewport(int x, int y, int w, int h)
   {
      // ThorVG allows changing the viewport only at the start of a rendering
      // sequence (before the first Canvas::add), which is where an offscreen
      // host calls this — right after constructing the canvas for the frame.
#if ELEMENTS_USE_THORVG
      if (_tvg_canvas)
         _tvg_canvas->viewport(x, y, w, h);
#endif
      _vp_x = x; _vp_y = y; _vp_w = w; _vp_h = h;
   }

   ///////////////////////////////////////////////////////////////////////////
   // Soft raster (試作): 図形・文字を CPU で直接塗る
   ///////////////////////////////////////////////////////////////////////////
   namespace
   {
      // -1 = 未設定 (環境変数で決める) / 0 = 無効 / 1 = 有効
      int soft_mode_state = -1;
   }

   bool canvas::soft_mode()
   {
#if !ELEMENTS_USE_THORVG
      return true;   // ThorVG 無しでは常に自前で描く
#endif
      if (soft_mode_state < 0)
      {
#if defined(__ORBIS__) || defined(__PROSPERO__)
         const char* v = nullptr;   // 環境変数の無い SDK (std::getenv が無い)
#else
         const char* v = std::getenv("ELEMENTS_RASTER");
#endif
         soft_mode_state = (v && std::strcmp(v, "soft") == 0) ? 1 : 0;
      }
      return soft_mode_state != 0;
   }

   void canvas::soft_mode(bool on)
   {
      soft_mode_state = on ? 1 : 0;
   }

   void canvas::note_pending(float x0, float y0, float x1, float y1)
   {
      if (!_pend_any)
      {
         _pend_x0 = x0; _pend_y0 = y0; _pend_x1 = x1; _pend_y1 = y1;
         _pend_any = true;
      }
      else
      {
         _pend_x0 = std::min(_pend_x0, x0); _pend_y0 = std::min(_pend_y0, y0);
         _pend_x1 = std::max(_pend_x1, x1); _pend_y1 = std::max(_pend_y1, y1);
      }
   }

   void canvas::defer_clear(int x0, int y0, int x1, int y1)
   {
      if (_sink && soft_mode())
      {
         // 受け口へはその場で渡す (塗りとまとめるのは画素へ直接描くときだけの工夫)
         commit_scratch();
         const detail::soft_rect r{std::max(x0, 0), std::max(y0, 0),
                                   std::min(x1, int(_width)), std::min(y1, int(_height))};
         if (!r.empty())
            _sink->clear(r);
         return;
      }
      if (!_buffer)
         return;
      _clr_x0 = std::max(x0, 0); _clr_y0 = std::max(y0, 0);
      _clr_x1 = std::min(x1, int(_width)); _clr_y1 = std::min(y1, int(_height));
      _clr_pending = _clr_x0 < _clr_x1 && _clr_y0 < _clr_y1;
      if (!soft_mode())
         resolve_clear();
   }

   void canvas::resolve_clear()
   {
      if (!_clr_pending)
         return;
      _clr_pending = false;
      detail::soft_target t;
      t.pixels = _buffer;
      t.width = int(_width);
      t.height = int(_height);
      t.stride = int(_width);
      detail::clear_rect(t, {_clr_x0, _clr_y0, _clr_x1, _clr_y1});
   }

   void canvas::set_render_sink(elements::render_sink* s)
   {
      commit_scratch();
      _sink = s;
      if (_own_sink && s != _own_sink.get())
         _own_sink.reset();
   }

   bool canvas::draw_cached_image(std::uint64_t id, std::uint32_t const* pixels, int w, int h,
                                  int stride, int x, int y, std::uint8_t alpha)
   {
      if (!_sink || !soft_mode() || !id)
         return false;
      detail::soft_rect rc;
      device_clip(rc.x0, rc.y0, rc.x1, rc.y1);
      if (rc.x0 >= x + w || rc.x1 <= x || rc.y0 >= y + h || rc.y1 <= y)
         return true;   // 見えない
      commit_scratch();   // 順番を保つ
      return _sink->draw_image(id, pixels, w, h, stride, x, y, alpha, rc);
   }

   void canvas::commit_scratch()
   {
      if (!_scr_any)
         return;
      _scr_any = false;
      if (_sink && _scr_x0 < _scr_x1 && _scr_y0 < _scr_y1)
         _sink->draw_bitmap(_scratch.data() + std::size_t(_scr_y0) * _width + _scr_x0,
                            _scr_x1 - _scr_x0, _scr_y1 - _scr_y0, int(_width), _scr_x0, _scr_y0);
   }

   void canvas::device_clip(int& x0, int& y0, int& x1, int& y1) const
   {
      detail::soft_rect rc{0, 0, int(_width), int(_height)};
      if (_vp_w >= 0)
         rc = {std::max(_vp_x, 0), std::max(_vp_y, 0),
               std::min(_vp_x + _vp_w, int(_width)), std::min(_vp_y + _vp_h, int(_height))};
      if (_state.clip)
      {
         // canvas のクリップは device 座標の軸に沿った矩形 (clip() 参照)
         if (_state.clip->pts.empty())
            rc = {0, 0, 0, 0};
         else
         {
            float cx0 = 1e30f, cy0 = 1e30f, cx1 = -1e30f, cy1 = -1e30f;
            for (auto const& p : _state.clip->pts)
            {
               cx0 = std::min(cx0, p.x); cy0 = std::min(cy0, p.y);
               cx1 = std::max(cx1, p.x); cy1 = std::max(cy1, p.y);
            }
            rc.x0 = std::max(rc.x0, int(std::floor(cx0 + 0.5f)));
            rc.y0 = std::max(rc.y0, int(std::floor(cy0 + 0.5f)));
            rc.x1 = std::min(rc.x1, int(std::floor(cx1 + 0.5f)));
            rc.y1 = std::min(rc.y1, int(std::floor(cy1 + 0.5f)));
         }
      }
      x0 = rc.x0; y0 = rc.y0; x1 = rc.x1; y1 = rc.y1;
   }

   bool canvas::begin_direct(detail::soft_target& out, detail::soft_rect const* bounds, bool take_clear)
   {
      if (_sink && soft_mode())
      {
         // 受け口へは作業用の画像で渡す: 前の分を渡してから、書く範囲だけ透明にして貸す
         commit_scratch();
         detail::soft_rect rc;
         device_clip(rc.x0, rc.y0, rc.x1, rc.y1);
         if (bounds)
            rc = {std::max(rc.x0, bounds->x0), std::max(rc.y0, bounds->y0),
                  std::min(rc.x1, bounds->x1), std::min(rc.y1, bounds->y1)};
         if (rc.empty())
            rc = {0, 0, 0, 0};
         const std::size_t n = std::size_t(_width) * _height;
         if (_scratch.size() < n)
         {
            if (_scratch.empty() && scratch_pool.size() >= n)
               _scratch.swap(scratch_pool);
            else
               _scratch.resize(n);
         }
         out.pixels = _scratch.data();
         out.width = int(_width);
         out.height = int(_height);
         out.stride = int(_width);
         out.zero = {};
         out.clip = rc;
         if (!rc.empty())
         {
            detail::clear_rect(out, rc);
            _scr_x0 = rc.x0; _scr_y0 = rc.y0; _scr_x1 = rc.x1; _scr_y1 = rc.y1;
            _scr_any = true;
         }
         return true;
      }
      if (!soft_mode() || !_buffer)
         return false;
      if (_has_pending)
      {
         // 先に積んだ ThorVG の描画 (画像など) と重なるなら済ませて順序を保つ。
         // 重ならなければ前後を入れ替えても結果は同じなので、まとめて後で済ませる
         // (ThorVG の 1 サイクルは画像 1 枚でも数十 us かかる)
         const bool overlap = !bounds || _pending_unbounded ||
            (float(bounds->x0) < _pend_x1 + 1 && float(bounds->x1) > _pend_x0 - 1 &&
             float(bounds->y0) < _pend_y1 + 1 && float(bounds->y1) > _pend_y0 - 1);
         if (overlap)
            flush_shapes();
      }
      out.zero = {};
      if (_clr_pending)
      {
         if (take_clear)
         {
            out.zero = {_clr_x0, _clr_y0, _clr_x1, _clr_y1};
            _clr_pending = false;
         }
         else
            resolve_clear();
      }
      out.pixels = _buffer;
      out.width = int(_width);
      out.height = int(_height);
      out.stride = int(_width);
      detail::soft_rect rc;
      device_clip(rc.x0, rc.y0, rc.x1, rc.y1);
      out.clip = rc;
      return true;
   }

   ///////////////////////////////////////////////////////////////////////////
   // soft モードの画像: ThorVG で「その倍率の絵」を一度だけ作って取っておき、
   // 以後は画素を直接重ねる (画像のたびに ThorVG の描画サイクルを回さない)
   ///////////////////////////////////////////////////////////////////////////
   namespace
   {
      struct picture_raster
      {
         void const* id = nullptr;      // 絵 (tvg::Picture) か画素の先頭
#if ELEMENTS_USE_THORVG
         tvg::Picture* pic = nullptr;   // ref() して持つ (アドレスが再利用されないように)
#endif
         std::shared_ptr<void const> keep;   // 画素の持ち主 (同上)
         float sx = 0, sy = 0, fx = 0, fy = 0;
         int w = 0, h = 0;
         std::vector<std::uint32_t> pixels;
      };

      struct picture_raster_cache
      {
         std::vector<picture_raster> entries;
         std::size_t total_px = 0;
         static constexpr std::size_t max_px = 8u << 20;      // 32MB
         static constexpr std::size_t max_entries = 512;

         // 終了時の静的破棄では何もしない (ThorVG の終了処理より後に走りうるため、絵の解放は OS に任せる)
         void clear()
         {
#if ELEMENTS_USE_THORVG
            for (auto& e : entries)
               if (e.pic) e.pic->unref();
#endif
            entries.clear();   // keep も一緒に放す
            total_px = 0;
         }

         picture_raster* find(void const* id, float sx, float sy, float fx, float fy, int w, int h)
         {
            for (auto& e : entries)
               if (e.id == id && e.sx == sx && e.sy == sy && e.fx == fx && e.fy == fy && e.w == w && e.h == h)
                  return &e;
            return nullptr;
         }

         picture_raster& add(picture_raster&& e)
         {
            if (total_px + std::size_t(e.w) * e.h > max_px || entries.size() >= max_entries)
               clear();
            total_px += std::size_t(e.w) * e.h;
            entries.push_back(std::move(e));
            return entries.back();
         }

         // 画素を持つ pixmap: 自前の拡大縮小で作る
         picture_raster const* get(pixmap const& pm, float sx, float sy, float fx, float fy, int w, int h)
         {
            if (auto* e = find(pm.pixels(), sx, sy, fx, fy, w, h))
               return e;
            picture_raster e;
            e.id = pm.pixels();
            e.keep = pm.pixel_owner();
            e.sx = sx; e.sy = sy; e.fx = fx; e.fy = fy; e.w = w; e.h = h;
            e.pixels.assign(std::size_t(w) * h, 0u);
            detail::scale_image(pm.pixels(), pm.pixel_width(), pm.pixel_height(), pm.pixel_width(),
                                sx, sy, fx, fy, e.pixels.data(), w, h);
            return &add(std::move(e));
         }

#if ELEMENTS_USE_THORVG
         picture_raster const* get(tvg::Picture* base, float sx, float sy, float fx, float fy, int w, int h)
         {
            for (auto& e : entries)
               if (e.id == base && e.sx == sx && e.sy == sy && e.fx == fx && e.fy == fy && e.w == w && e.h == h)
                  return &e;
            if (total_px + std::size_t(w) * h > max_px || entries.size() >= max_entries)
               clear();   // 単純に全部捨てる (アニメで倍率が毎フレーム変わる絵などで溢れる)
            picture_raster e;
            e.sx = sx; e.sy = sy; e.fx = fx; e.fy = fy; e.w = w; e.h = h;
            e.pixels.assign(std::size_t(w) * h, 0u);
            auto* cv = tvg::SwCanvas::gen(tvg::EngineOption::None);
            if (!cv)
               return nullptr;
            cv->target(e.pixels.data(), std::uint32_t(w), std::uint32_t(w), std::uint32_t(h),
                       tvg::ColorSpace::ARGB8888);
            if (auto* dup = static_cast<tvg::Picture*>(base->duplicate()))
            {
               dup->transform({sx, 0, fx, 0, sy, fy, 0, 0, 1});
               cv->add(dup);
               cv->update();
               cv->draw(false);
               cv->sync();
            }
            delete cv;
            base->ref();
            e.pic = base;
            e.id = base;
            return &add(std::move(e));
         }
#endif
      };

      picture_raster_cache& picture_cache()
      {
         static picture_raster_cache c;
         return c;
      }
   }

   bool canvas::draw_picture_direct(pixmap const& pm, elements::rect src, elements::rect dest)
   {
      auto const& m = _state.matrix;
      const float scale = pm.scale();
      std::uint32_t const* px = pm.pixels();
#if ELEMENTS_USE_THORVG
      tvg::Picture* base = px ? nullptr : pm.picture();
#else
      if (!px)
         return true;   // 画素の無い絵 (ベクタ) は描けない
#endif
      const float ga = std::clamp(_state.global_alpha, 0.0f, 1.0f);
      const std::uint32_t a8 = std::uint32_t(ga * 255.0f + 0.5f);
      const int pw = pm.pixel_width(), ph = pm.pixel_height();
      if (pw <= 0 || ph <= 0)
         return true;

      // 絵の画素 → 論理: x = sx * px + tx (ThorVG 経路と同じ写像)
      const float sx = scale * dest.width() / src.width();
      const float sy = scale * dest.height() / src.height();
      const float tx = dest.left - src.left * dest.width() / src.width();
      const float ty = dest.top - src.top * dest.height() / src.height();

      if (m.e12 != 0 || m.e21 != 0 || m.e11 <= 0 || m.e22 <= 0)
      {
         // 回転・反転: 画素を持つものだけ自前で (ベクタの絵は ThorVG)
         if (!px)
            return false;
         // 画素 → device の行列とその逆
         const float a11 = m.e11 * sx, a12 = m.e12 * sy, a13 = m.e11 * tx + m.e12 * ty + m.e13;
         const float a21 = m.e21 * sx, a22 = m.e22 * sy, a23 = m.e21 * tx + m.e22 * ty + m.e23;
         const float det = a11 * a22 - a12 * a21;
         if (std::fabs(det) < 1e-12f)
            return true;
         const float i11 = a22 / det, i12 = -a12 / det, i21 = -a21 / det, i22 = a11 / det;
         const float i13 = -(i11 * a13 + i12 * a23), i23 = -(i21 * a13 + i22 * a23);
         // 書く範囲: dest の 4 隅の外接矩形 (ThorVG 経路の切り抜きと同じ)
         float xs[4], ys[4];
         const float cx[4] = {dest.left, dest.right, dest.right, dest.left};
         const float cy[4] = {dest.top, dest.top, dest.bottom, dest.bottom};
         for (int i = 0; i < 4; ++i)
         {
            xs[i] = m.e11 * cx[i] + m.e12 * cy[i] + m.e13;
            ys[i] = m.e21 * cx[i] + m.e22 * cy[i] + m.e23;
         }
         const detail::soft_rect bounds{int(std::floor(std::min({xs[0], xs[1], xs[2], xs[3]}))),
                                        int(std::floor(std::min({ys[0], ys[1], ys[2], ys[3]}))),
                                        int(std::ceil(std::max({xs[0], xs[1], xs[2], xs[3]}))),
                                        int(std::ceil(std::max({ys[0], ys[1], ys[2], ys[3]})))};
         detail::soft_target t;
         if (!begin_direct(t, &bounds))
            return false;
         detail::draw_image_affine(t, bounds, px, pw, ph, pw, i11, i12, i13, i21, i22, i23, a8);
         return true;
      }

      // 絵の座標 → device: x' = ax * x + bx
      const float ax = m.e11 * sx, ay = m.e22 * sy;
      const float bx = m.e11 * tx + m.e13, by = m.e22 * ty + m.e23;
      const float ox = std::floor(bx), oy = std::floor(by);
      // 小数部は 1/8 px に丸めて絵に焼く (位置の小数ごとに作り直しすぎないように)
      const float fx = std::round((bx - ox) * 8.0f) / 8.0f, fy = std::round((by - oy) * 8.0f) / 8.0f;
      const int w = int(std::ceil(pw * ax + fx)), h = int(std::ceil(ph * ay + fy));
      if (w <= 0 || h <= 0)
         return true;

      // 書く範囲: dest の device 矩形
      const detail::soft_rect bounds{int(std::floor(m.e11 * dest.left + m.e13)),
                                     int(std::floor(m.e22 * dest.top + m.e23)),
                                     int(std::ceil(m.e11 * dest.right + m.e13)),
                                     int(std::ceil(m.e22 * dest.bottom + m.e23))};
      const bool same_size = px && ax == 1.0f && ay == 1.0f;
      const bool large = std::size_t(w) * h > (2u << 20);
      if (large && !px)
         return false;   // 大きなベクタの絵は取っておかず ThorVG で
      detail::soft_target t;
      if (!begin_direct(t, &bounds))
         return false;
      if (!a8)
         return true;

      if (large && !same_size)
      {
         // 大きな絵の拡大縮小: 取っておかず毎回直接
         const float i11 = 1.0f / ax, i22 = 1.0f / ay;
         detail::draw_image_affine(t, bounds, px, pw, ph, pw, i11, 0, -bx * i11, 0, i22, -by * i22, a8);
         return true;
      }

      // 等倍の画素はそのまま、それ以外は倍率ごとに作って取っておく
      std::uint32_t const* img = nullptr;
      int iw = w, ih = h, istride = w, ix = int(ox), iy = int(oy);
      if (same_size)
      {
         img = px;
         iw = pw; ih = ph; istride = pw;
         ix = int(ox) + int(std::nearbyint(fx));
         iy = int(oy) + int(std::nearbyint(fy));
      }
      else
      {
#if ELEMENTS_USE_THORVG
         auto const* e = px ? picture_cache().get(pm, ax, ay, fx, fy, w, h)
                            : picture_cache().get(base, ax, ay, fx, fy, w, h);
#else
         auto const* e = picture_cache().get(pm, ax, ay, fx, fy, w, h);
#endif
         if (!e)
            return false;
         img = e->pixels.data();
      }
      const int x0 = std::max({t.clip.x0, bounds.x0, ix}), x1 = std::min({t.clip.x1, bounds.x1, ix + iw});
      const int y0 = std::max({t.clip.y0, bounds.y0, iy}), y1 = std::min({t.clip.y1, bounds.y1, iy + ih});
      if (x0 >= x1 || y0 >= y1)
         return true;
      for (int y = y0; y < y1; ++y)
         detail::blend_premul_span(t.pixels + std::size_t(y) * t.stride + x0,
                                   img + std::size_t(y - iy) * istride + (x0 - ix),
                                   x1 - x0, a8);
      return true;
   }

   bool canvas::soft_gradient_style(bool stroke, detail::soft_gradient& g) const
   {
      auto const& style = stroke ? _state.stroke_style_data : _state.fill_style_data;
      auto const* gd = std::get_if<gradient_data>(&style);
      if (!gd || gd->stops.empty())
         return false;
      auto to8 = [](float v) { return std::uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
      const vg::matrix inv = invert(_state.matrix);
      if (gd->is_linear)
      {
         // 線形: 位置 t は user 空間で start→end へ射影した割合。device 画素からは
         // 逆行列で user へ戻すので、t は device 座標の 1 次式になる
         const float dx = gd->end.x - gd->start.x, dy = gd->end.y - gd->start.y;
         const float l2 = dx * dx + dy * dy;
         if (l2 <= 0)
            return false;
         g.radial = false;
         g.gx = (inv.e11 * dx + inv.e21 * dy) / l2;
         g.gy = (inv.e12 * dx + inv.e22 * dy) / l2;
         g.g0 = ((inv.e13 - gd->start.x) * dx + (inv.e23 - gd->start.y) * dy) / l2;
         if (std::fabs(g.gx) < 1e-9f) g.gx = 0.0f;
      }
      else
      {
         // 放射: ThorVG と同じく c2 / c2_radius が外側の円、c1 / c1_radius が焦点の円
         if (gd->c2_radius <= 0)
            return false;
         g.radial = true;
         g.i11 = inv.e11; g.i12 = inv.e12; g.i13 = inv.e13;
         g.i21 = inv.e21; g.i22 = inv.e22; g.i23 = inv.e23;
         g.cx = gd->c2.x; g.cy = gd->c2.y; g.r = gd->c2_radius;
         g.fx = gd->c1.x; g.fy = gd->c1.y; g.fr = std::max(0.0f, gd->c1_radius);
      }
      // 色表: 止めの間を straight の RGBA で補間し、不透明度を掛けて前乗算 (端は延長)
      auto const& stops = gd->stops;
      const float ga = std::clamp(_state.global_alpha, 0.0f, 1.0f);
      // 同じ止めと不透明度なら前回の色表をそのまま使う (UI では同じグラデーションを繰り返し塗る)
      auto& lut_key = g.key;
      std::size_t key_n = 0;
      auto key_put = [&](float v) {
         if (key_n < lut_key.size() && lut_key[key_n] == v) { ++key_n; return true; }
         if (key_n < lut_key.size()) lut_key.resize(key_n);
         lut_key.push_back(v);
         ++key_n;
         return false;
      };
      bool same = key_put(ga);
      for (auto const& st : stops)
      {
         same &= key_put(st.offset);
         same &= key_put(st.color.red);
         same &= key_put(st.color.green);
         same &= key_put(st.color.blue);
         same &= key_put(st.color.alpha);
      }
      same &= key_n == lut_key.size();
      lut_key.resize(key_n);
      std::size_t si = 0;
      for (int i = 0; !same && i < 256; ++i)
      {
         const float tv = float(i) / 255.0f;
         while (si + 1 < stops.size() && stops[si + 1].offset <= tv) ++si;
         color col = stops[si].color;
         if (tv <= stops.front().offset)
            col = stops.front().color;
         else if (si + 1 < stops.size())
         {
            auto const& s0 = stops[si];
            auto const& s1 = stops[si + 1];
            const float span = s1.offset - s0.offset;
            const float f = span > 0 ? (tv - s0.offset) / span : 0.0f;
            col = color{s0.color.red + (s1.color.red - s0.color.red) * f,
                        s0.color.green + (s1.color.green - s0.color.green) * f,
                        s0.color.blue + (s1.color.blue - s0.color.blue) * f,
                        s0.color.alpha + (s1.color.alpha - s0.color.alpha) * f};
         }
         const std::uint32_t a8 = to8(col.alpha * ga);
         g.lut[i] = (a8 << 24) | ((std::uint32_t(to8(col.red)) * a8 + 127) / 255 << 16)
                  | ((std::uint32_t(to8(col.green)) * a8 + 127) / 255 << 8)
                  | ((std::uint32_t(to8(col.blue)) * a8 + 127) / 255);
      }
      return true;
   }

   bool canvas::soft_draw(bool stroke)
   {
      auto const& style = stroke ? _state.stroke_style_data : _state.fill_style_data;
      auto const* c = std::get_if<color>(&style);
      auto const* gd = std::get_if<gradient_data>(&style);
      if (!c && !(gd && !gd->stops.empty()))
         return false;
      if (!soft_mode() || !(_buffer || _sink))
         return false;
      // これから塗る device 範囲 (制御点の外接矩形 + 線の太さ + AA の 1px)
      detail::soft_rect bounds{0, 0, 0, 0};
      {
         auto const& m = _state.matrix;
         float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
         for (auto const& p : _path_pts)
         {
            const float x = m.e11 * p.x + m.e12 * p.y + m.e13;
            const float y = m.e21 * p.x + m.e22 * p.y + m.e23;
            x0 = std::min(x0, x); y0 = std::min(y0, y);
            x1 = std::max(x1, x); y1 = std::max(y1, y);
         }
         float pad = 1.0f;
         if (stroke)
            pad += 0.5f * _state.line_width_val * std::sqrt(std::fabs(m.e11 * m.e22 - m.e12 * m.e21)) * 1.5f;
         bounds = {int(std::floor(x0 - pad)), int(std::floor(y0 - pad)),
                   int(std::ceil(x1 + pad)), int(std::ceil(y1 + pad))};
      }
      auto to8s = [](float v) { return std::uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
      if (_sink)
      {
         // 受け口が描けるならそのまま渡す。描けなければ下の CPU の経路で画像にして渡す
         commit_scratch();
         if (_path_cmds.empty())
            return true;
         detail::soft_rect clip;
         device_clip(clip.x0, clip.y0, clip.x1, clip.y1);
         clip = {std::max(clip.x0, bounds.x0), std::max(clip.y0, bounds.y0),
                 std::min(clip.x1, bounds.x1), std::min(clip.y1, bounds.y1)};
         if (clip.empty())
            return true;
         render_sink::path_ref path{_path_cmds.data(), _path_cmds.size(),
                                    _path_pts.data(), _path_pts.size()};
         render_sink::paint p;
         static detail::soft_gradient sg;
         if (gd)
         {
            if (!soft_gradient_style(stroke, sg))
               return false;
            p.gradient = &sg;
         }
         else
         {
            p.r = to8s(c->red); p.g = to8s(c->green); p.b = to8s(c->blue);
            p.a = to8s(c->alpha * _state.global_alpha);
         }
         const bool done = stroke
            ? _sink->stroke(path, _state.matrix, _state.line_width_val, p, clip)
            : _sink->fill(path, _state.matrix, p, _state.fill_rule_val == vg::fill_rule::EvenOdd, clip);
         if (done)
            return true;
      }
      detail::soft_target t;
      // 単色の塗りだけは遅らせたクリアを引き受けられる (fill_axis_rect がまとめて書く)
      if (!begin_direct(t, &bounds, !stroke && !gd))
         return false;
      if (t.clip.empty() || _path_cmds.empty())
      {
         if (!t.zero.empty())
            detail::clear_rect(t, t.zero);
         return true;
      }
      auto to8 = [](float v) { return std::uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
      static detail::soft_raster rs;
      if (gd)
      {
         static detail::soft_gradient g;
         if (!soft_gradient_style(stroke, g))
            return false;
         if (stroke)
            rs.stroke(t, _path_cmds.data(), _path_cmds.size(), _path_pts.data(), _path_pts.size(),
                      _state.matrix, _state.line_width_val, g);
         else
            rs.fill(t, _path_cmds.data(), _path_cmds.size(), _path_pts.data(), _path_pts.size(),
                    _state.matrix, g, _state.fill_rule_val == vg::fill_rule::EvenOdd);
         return true;
      }
      const std::uint8_t a = to8(c->alpha * _state.global_alpha);
      if (stroke)
         rs.stroke(t, _path_cmds.data(), _path_cmds.size(), _path_pts.data(), _path_pts.size(),
                   _state.matrix, _state.line_width_val, to8(c->red), to8(c->green), to8(c->blue), a);
      else
         rs.fill(t, _path_cmds.data(), _path_cmds.size(), _path_pts.data(), _path_pts.size(),
                 _state.matrix, to8(c->red), to8(c->green), to8(c->blue), a,
                 _state.fill_rule_val == vg::fill_rule::EvenOdd);
      return true;
   }

   ///////////////////////////////////////////////////////////////////////////
   // Flush
   ///////////////////////////////////////////////////////////////////////////
   void canvas::flush()
   {
      commit_scratch();
      flush_shapes();
   }

#if ELEMENTS_USE_THORVG
   void canvas::add_pending(tvg::Paint* paint)
   {
      if (!paint || !_tvg_canvas)
         return;
      _tvg_canvas->add(paint);
      _has_pending = true;
      _pending_unbounded = true;
   }

#endif

   void canvas::flush_shapes()
   {
#if !ELEMENTS_USE_THORVG
      return;   // 自前の描画は塗った時点で済んでいる
#else
      if (_has_pending && _tvg_canvas)
      {
         resolve_clear();
         _tvg_canvas->update();
         _tvg_canvas->draw(false);
         _tvg_canvas->sync();
         _tvg_canvas->remove();
         _has_pending = false;
         _pending_unbounded = false;
         _pend_any = false;
         ++_flush_gen;   // 以後、 キャッシュ済 paint を再び add してよい
      }
#endif
   }

   ///////////////////////////////////////////////////////////////////////////
   // Shape creation helpers
   ///////////////////////////////////////////////////////////////////////////
#if ELEMENTS_USE_THORVG
   tvg::Shape* canvas::make_shape() const
   {
      auto* shape = tvg::Shape::gen();
      if (!_path_cmds.empty())
         shape->appendPath(detail::to_tvg(_path_cmds.data()), _path_cmds.size(),
                           detail::to_tvg(_path_pts.data()), _path_pts.size());
      return shape;
   }

   tvg::Shape* canvas::make_clip_shape() const
   {
      if (!_state.clip)
         return nullptr;
      auto* shape = tvg::Shape::gen();
      shape->appendPath(detail::to_tvg(_state.clip->cmds.data()), _state.clip->cmds.size(),
                        detail::to_tvg(_state.clip->pts.data()), _state.clip->pts.size());
      shape->transform(detail::to_tvg(_state.clip->transform));
      shape->fillRule(detail::to_tvg(_state.clip->rule));
      return shape;
   }

   void canvas::apply_transform(tvg::Paint* paint) const
   {
      paint->transform(detail::to_tvg(_state.matrix));
   }

   void canvas::apply_fill_to_shape(tvg::Shape* shape) const
   {
      const float ga = _state.global_alpha;
      if (auto* c = std::get_if<color>(&_state.fill_style_data))
      {
         shape->fill(
            to_u8(c->red),
            to_u8(c->green),
            to_u8(c->blue),
            to_u8(c->alpha * ga)
         );
      }
      else if (auto* gd = std::get_if<gradient_data>(&_state.fill_style_data))
      {
         if (gd->is_linear)
         {
            auto* grad = tvg::LinearGradient::gen();
            grad->linear(gd->start.x, gd->start.y, gd->end.x, gd->end.y);

            std::vector<tvg::Fill::ColorStop> stops;
            for (auto& cs : gd->stops)
            {
               stops.push_back({
                  cs.offset,
                  to_u8(cs.color.red),
                  to_u8(cs.color.green),
                  to_u8(cs.color.blue),
                  to_u8(cs.color.alpha * ga)
               });
            }
            grad->colorStops(stops.data(), stops.size());
            // No grad->transform() — gradient coords are in the same user space
            // as the shape path; shape->transform() moves both together.
            shape->fill(grad);
         }
         else
         {
            auto* grad = tvg::RadialGradient::gen();
            grad->radial(gd->c2.x, gd->c2.y, gd->c2_radius,
                         gd->c1.x, gd->c1.y, gd->c1_radius);

            std::vector<tvg::Fill::ColorStop> stops;
            for (auto& cs : gd->stops)
            {
               stops.push_back({
                  cs.offset,
                  to_u8(cs.color.red),
                  to_u8(cs.color.green),
                  to_u8(cs.color.blue),
                  to_u8(cs.color.alpha * ga)
               });
            }
            grad->colorStops(stops.data(), stops.size());
            shape->fill(grad);
         }
      }
   }

   void canvas::apply_stroke_to_shape(tvg::Shape* shape) const
   {
      shape->strokeWidth(_state.line_width_val);

      const float ga = _state.global_alpha;
      if (auto* c = std::get_if<color>(&_state.stroke_style_data))
      {
         shape->strokeFill(
            to_u8(c->red),
            to_u8(c->green),
            to_u8(c->blue),
            to_u8(c->alpha * ga)
         );
      }
      else if (auto* gd = std::get_if<gradient_data>(&_state.stroke_style_data))
      {
         if (gd->is_linear)
         {
            auto* grad = tvg::LinearGradient::gen();
            grad->linear(gd->start.x, gd->start.y, gd->end.x, gd->end.y);

            std::vector<tvg::Fill::ColorStop> stops;
            for (auto& cs : gd->stops)
            {
               stops.push_back({
                  cs.offset,
                  to_u8(cs.color.red),
                  to_u8(cs.color.green),
                  to_u8(cs.color.blue),
                  to_u8(cs.color.alpha * ga)
               });
            }
            grad->colorStops(stops.data(), stops.size());
            grad->transform(detail::to_tvg(_state.matrix));
            shape->strokeFill(grad);
         }
         else
         {
            auto* grad = tvg::RadialGradient::gen();
            grad->radial(gd->c2.x, gd->c2.y, gd->c2_radius,
                         gd->c1.x, gd->c1.y, gd->c1_radius);

            std::vector<tvg::Fill::ColorStop> stops;
            for (auto& cs : gd->stops)
            {
               stops.push_back({
                  cs.offset,
                  to_u8(cs.color.red),
                  to_u8(cs.color.green),
                  to_u8(cs.color.blue),
                  to_u8(cs.color.alpha * ga)
               });
            }
            grad->colorStops(stops.data(), stops.size());
            grad->transform(detail::to_tvg(_state.matrix));
            shape->strokeFill(grad);
         }
      }
   }
#endif

   ///////////////////////////////////////////////////////////////////////////
   // Transforms
   ///////////////////////////////////////////////////////////////////////////
   void canvas::translate(point p)
   {
      vg::matrix t = {1, 0, p.x, 0, 1, p.y, 0, 0, 1};
      _state.matrix = multiply(_state.matrix, t);
   }

   void canvas::rotate(float rad)
   {
      float c = std::cos(rad);
      float s = std::sin(rad);
      vg::matrix r = {c, -s, 0, s, c, 0, 0, 0, 1};
      _state.matrix = multiply(_state.matrix, r);
   }

   void canvas::scale(point p)
   {
      vg::matrix s = {p.x, 0, 0, 0, p.y, 0, 0, 0, 1};
      _state.matrix = multiply(_state.matrix, s);
   }

   void canvas::skew(float sx, float sy)
   {
      // Match Cairo: cairo_matrix_init(&mat, 1, 0, sx, 1, 0, sy)
      // x' = x + sx*y, y' = y + sy
      vg::matrix m = {1, sx, 0, 0, 1, sy, 0, 0, 1};
      _state.matrix = multiply(_state.matrix, m);
   }

   point canvas::device_to_user(point p) const
   {
      // Compute relative transform (current vs initial)
      vg::matrix xaf = multiply(_state.matrix, _inv_initial);
      vg::matrix inv_xaf = invert(xaf);
      return transform_point(inv_xaf, p);
   }

   point canvas::user_to_device(point p) const
   {
      vg::matrix xaf = multiply(_state.matrix, _inv_initial);
      return transform_point(xaf, p);
   }

   ///////////////////////////////////////////////////////////////////////////
   // Paths
   ///////////////////////////////////////////////////////////////////////////
   void canvas::begin_path()
   {
      _path_cmds.clear();
      _path_pts.clear();
   }

   void canvas::close_path()
   {
      _path_cmds.push_back(vg::path_command::Close);
      _current_pt = _subpath_start;
   }

   void canvas::fill()
   {
      if (soft_mode() && soft_draw(false))
      {
         _path_cmds.clear();
         _path_pts.clear();
         return;
      }
#if !ELEMENTS_USE_THORVG
      _path_cmds.clear();
      _path_pts.clear();
      return;   // 自前で塗れない塗り (無効なグラデーションなど) は描かない
#else
      auto* shape = make_shape();
      shape->fillRule(detail::to_tvg(_state.fill_rule_val));
      apply_fill_to_shape(shape);
      apply_transform(shape);

      if (auto* clip_shape = make_clip_shape())
         shape->clip(clip_shape);

      _tvg_canvas->add(shape);
      _has_pending = true;
      _pending_unbounded = true;
#endif

      _path_cmds.clear();
      _path_pts.clear();
   }

   void canvas::fill_preserve()
   {
      if (soft_mode() && soft_draw(false))
      {
         return;
      }
#if !ELEMENTS_USE_THORVG
      return;   // 自前で塗れない塗り (無効なグラデーションなど) は描かない
#else
      auto* shape = make_shape();
      shape->fillRule(detail::to_tvg(_state.fill_rule_val));
      apply_fill_to_shape(shape);
      apply_transform(shape);

      if (auto* clip_shape = make_clip_shape())
         shape->clip(clip_shape);

      _tvg_canvas->add(shape);
      _has_pending = true;
      _pending_unbounded = true;
#endif
      // Path is preserved (not cleared)
   }

   void canvas::stroke()
   {
      if (soft_mode() && soft_draw(true))
      {
         _path_cmds.clear();
         _path_pts.clear();
         return;
      }
#if !ELEMENTS_USE_THORVG
      _path_cmds.clear();
      _path_pts.clear();
      return;   // 自前で塗れない塗り (無効なグラデーションなど) は描かない
#else
      auto* shape = make_shape();
      apply_stroke_to_shape(shape);
      // No fill for stroke-only
      shape->fill(0, 0, 0, 0);
      apply_transform(shape);

      if (auto* clip_shape = make_clip_shape())
         shape->clip(clip_shape);

      _tvg_canvas->add(shape);
      _has_pending = true;
      _pending_unbounded = true;
#endif

      _path_cmds.clear();
      _path_pts.clear();
   }

   void canvas::stroke_preserve()
   {
      if (soft_mode() && soft_draw(true))
      {
         return;
      }
#if !ELEMENTS_USE_THORVG
      return;   // 自前で塗れない塗り (無効なグラデーションなど) は描かない
#else
      auto* shape = make_shape();
      apply_stroke_to_shape(shape);
      shape->fill(0, 0, 0, 0);
      apply_transform(shape);

      if (auto* clip_shape = make_clip_shape())
         shape->clip(clip_shape);

      _tvg_canvas->add(shape);
      _has_pending = true;
      _pending_unbounded = true;
#endif
      // Path is preserved
   }

   void canvas::clip()
   {
      // Compute the bounding box of the new clip path in device coordinates
      auto transform_pt = [](vg::matrix const& m, vg::point const& p) -> vg::point {
         return {m.e11*p.x + m.e12*p.y + m.e13,
                 m.e21*p.x + m.e22*p.y + m.e23};
      };

      float new_min_x = 1e30f, new_min_y = 1e30f;
      float new_max_x = -1e30f, new_max_y = -1e30f;
      for (auto& pt : _path_pts)
      {
         auto dp = transform_pt(_state.matrix, pt);
         new_min_x = std::min(new_min_x, dp.x);
         new_min_y = std::min(new_min_y, dp.y);
         new_max_x = std::max(new_max_x, dp.x);
         new_max_y = std::max(new_max_y, dp.y);
      }

      // If there is an existing clip, intersect bounding boxes
      if (_state.clip && !_state.clip->pts.empty())
      {
         float old_min_x = 1e30f, old_min_y = 1e30f;
         float old_max_x = -1e30f, old_max_y = -1e30f;
         for (auto& pt : _state.clip->pts)
         {
            auto dp = transform_pt(_state.clip->transform, pt);
            old_min_x = std::min(old_min_x, dp.x);
            old_min_y = std::min(old_min_y, dp.y);
            old_max_x = std::max(old_max_x, dp.x);
            old_max_y = std::max(old_max_y, dp.y);
         }

         // Intersect the two bounding boxes in device space
         new_min_x = std::max(new_min_x, old_min_x);
         new_min_y = std::max(new_min_y, old_min_y);
         new_max_x = std::min(new_max_x, old_max_x);
         new_max_y = std::min(new_max_y, old_max_y);

         // Clamp to non-negative area
         if (new_max_x < new_min_x) new_max_x = new_min_x;
         if (new_max_y < new_min_y) new_max_y = new_min_y;
      }

      // Store intersected clip as an axis-aligned rect in device space
      // (identity transform since coordinates are already in device space)
      auto cd = std::make_shared<clip_data>();
      cd->cmds = {
         vg::path_command::MoveTo,
         vg::path_command::LineTo,
         vg::path_command::LineTo,
         vg::path_command::LineTo,
         vg::path_command::Close
      };
      cd->pts = {
         {new_min_x, new_min_y},
         {new_max_x, new_min_y},
         {new_max_x, new_max_y},
         {new_min_x, new_max_y}
      };
      cd->transform = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // identity
      cd->rule = vg::fill_rule::NonZero;
      _state.clip = cd;

      _path_cmds.clear();
      _path_pts.clear();
   }

   rect canvas::clip_extent() const
   {
      if (!_state.clip || _state.clip->pts.empty())
         return {0, 0, float(_width)/_scale, float(_height)/_scale};

      float min_x = 1e30f, min_y = 1e30f;
      float max_x = -1e30f, max_y = -1e30f;
      auto& m = _state.clip->transform;
      for (auto& pt : _state.clip->pts)
      {
         float x = m.e11*pt.x + m.e12*pt.y + m.e13;
         float y = m.e21*pt.x + m.e22*pt.y + m.e23;
         min_x = std::min(min_x, x);
         min_y = std::min(min_y, y);
         max_x = std::max(max_x, x);
         max_y = std::max(max_y, y);
      }
      // Clip points are in absolute device (pixel) space.
      // Convert back to user coords using inverse of current state matrix.
      auto inv = invert(_state.matrix);
      auto tl = transform_point(inv, point{min_x, min_y});
      auto br = transform_point(inv, point{max_x, max_y});
      return {tl.x, tl.y, br.x, br.y};
   }

   bool canvas::hit_test(point p) const
   {
      // Simple point-in-path test using winding/even-odd rule
      // Transform point to path space
      if (_path_pts.size() < 3)
         return false;

      int crossings = 0;
      size_t pt_idx = 0;
      float px = p.x, py = p.y;

      vg::point prev = {0, 0};
      bool have_prev = false;

      for (size_t i = 0; i < _path_cmds.size(); ++i)
      {
         switch (_path_cmds[i])
         {
            case vg::path_command::MoveTo:
               prev = _path_pts[pt_idx++];
               have_prev = true;
               break;
            case vg::path_command::LineTo:
            {
               auto cur = _path_pts[pt_idx++];
               if (have_prev)
               {
                  float y0 = prev.y, y1 = cur.y;
                  float x0 = prev.x, x1 = cur.x;
                  if ((y0 <= py && y1 > py) || (y1 <= py && y0 > py))
                  {
                     float t = (py - y0) / (y1 - y0);
                     if (px < x0 + t * (x1 - x0))
                        ++crossings;
                  }
               }
               prev = cur;
               break;
            }
            case vg::path_command::CubicTo:
               // Approximate: skip complex cubic intersection
               pt_idx += 3;
               if (pt_idx <= _path_pts.size())
                  prev = _path_pts[pt_idx - 1];
               break;
            case vg::path_command::Close:
               break;
         }
      }

      if (_state.fill_rule_val == vg::fill_rule::EvenOdd)
         return (crossings & 1) != 0;
      else
         return crossings != 0;
   }

   rect canvas::fill_extent() const
   {
      if (_path_pts.empty())
         return {0, 0, 0, 0};

      float min_x = 1e30f, min_y = 1e30f;
      float max_x = -1e30f, max_y = -1e30f;
      for (auto& pt : _path_pts)
      {
         min_x = std::min(min_x, pt.x);
         min_y = std::min(min_y, pt.y);
         max_x = std::max(max_x, pt.x);
         max_y = std::max(max_y, pt.y);
      }
      return elements::rect(min_x, min_y, max_x, max_y);
   }

   void canvas::move_to(point p)
   {
      _path_cmds.push_back(vg::path_command::MoveTo);
      _path_pts.push_back({p.x, p.y});
      _subpath_start = {p.x, p.y};
      _current_pt = {p.x, p.y};
   }

   void canvas::line_to(point p)
   {
      _path_cmds.push_back(vg::path_command::LineTo);
      _path_pts.push_back({p.x, p.y});
      _current_pt = {p.x, p.y};
   }

   void canvas::arc_to(point /* p1 */, point /* p2 */, float /* radius */)
   {
      assert(false); // unimplemented (same as Cairo version)
   }

   void canvas::arc(
      point p, float radius,
      float start_angle, float end_angle,
      bool ccw
   )
   {
      // Approximate arc with cubic Bezier curves
      // Normalize angles
      if (ccw && end_angle > start_angle)
         end_angle -= 2 * M_PI;
      if (!ccw && end_angle < start_angle)
         end_angle += 2 * M_PI;

      float angle_diff = end_angle - start_angle;
      if (std::abs(angle_diff) < 1e-6f)
         return;

      // Split into segments of at most PI/2
      int num_segments = std::max(1, int(std::ceil(std::abs(angle_diff) / (M_PI / 2))));
      float seg_angle = angle_diff / num_segments;

      for (int i = 0; i < num_segments; ++i)
      {
         float a1 = start_angle + i * seg_angle;
         float a2 = a1 + seg_angle;

         float cos1 = std::cos(a1), sin1 = std::sin(a1);
         float cos2 = std::cos(a2), sin2 = std::sin(a2);

         // Compute control points for cubic Bezier approximation
         float alpha = 4.0f * std::tan((a2 - a1) / 4.0f) / 3.0f;

         float x1 = p.x + radius * cos1;
         float y1 = p.y + radius * sin1;
         float x2 = p.x + radius * cos2;
         float y2 = p.y + radius * sin2;

         float cx1 = x1 - alpha * radius * sin1;
         float cy1 = y1 + alpha * radius * cos1;
         float cx2 = x2 + alpha * radius * sin2;
         float cy2 = y2 - alpha * radius * cos2;

         if (i == 0 && _path_cmds.empty())
         {
            _path_cmds.push_back(vg::path_command::MoveTo);
            _path_pts.push_back({x1, y1});
            _subpath_start = {x1, y1};
         }
         else if (i == 0)
         {
            // Line to start of arc if path already has content
            _path_cmds.push_back(vg::path_command::LineTo);
            _path_pts.push_back({x1, y1});
         }

         _path_cmds.push_back(vg::path_command::CubicTo);
         _path_pts.push_back({cx1, cy1});
         _path_pts.push_back({cx2, cy2});
         _path_pts.push_back({x2, y2});
         _current_pt = {x2, y2};
      }
   }

   void canvas::rect(struct rect r)
   {
      add_rect(r);
   }

   void canvas::add_rect(struct rect r)
   {
      _path_cmds.push_back(vg::path_command::MoveTo);
      _path_pts.push_back({r.left, r.top});

      _path_cmds.push_back(vg::path_command::LineTo);
      _path_pts.push_back({r.right, r.top});

      _path_cmds.push_back(vg::path_command::LineTo);
      _path_pts.push_back({r.right, r.bottom});

      _path_cmds.push_back(vg::path_command::LineTo);
      _path_pts.push_back({r.left, r.bottom});

      _path_cmds.push_back(vg::path_command::Close);

      _subpath_start = {r.left, r.top};
      _current_pt = {r.left, r.top};
   }

   void canvas::add_round_rect(struct rect r_, float radius)
   {
      auto x = r_.left;
      auto y = r_.top;
      auto r = r_.right;
      auto b = r_.bottom;
      radius = std::min(radius, std::min(r_.width(), r_.height()) / 2);

      // Build round rect using arcs at corners
      // Start at top-right, going clockwise
      move_to({r - radius, y});
      arc({r - radius, y + radius}, radius, -M_PI/2, 0);          // top-right
      arc({r - radius, b - radius}, radius, 0, M_PI/2);           // bottom-right
      arc({x + radius, b - radius}, radius, M_PI/2, M_PI);        // bottom-left
      arc({x + radius, y + radius}, radius, M_PI, M_PI*1.5);      // top-left
      close_path();
   }

   void canvas::round_rect(struct rect r, float radius)
   {
      add_round_rect(r, radius);
   }

   ///////////////////////////////////////////////////////////////////////////
   // Styles
   ///////////////////////////////////////////////////////////////////////////
   void canvas::fill_style(color c)
   {
      _state.fill_style_data = c;
   }

   void canvas::stroke_style(color c)
   {
      _state.stroke_style_data = c;
   }

   void canvas::line_width(float w)
   {
      _state.line_width_val = w;
   }

   void canvas::fill_style(linear_gradient const& gr)
   {
      gradient_data gd;
      gd.is_linear = true;
      gd.start = gr.start;
      gd.end = gr.end;
      gd.stops = gr.space;
      _state.fill_style_data = gd;
   }

   void canvas::fill_style(radial_gradient const& gr)
   {
      gradient_data gd;
      gd.is_linear = false;
      gd.c1 = gr.c1;
      gd.c1_radius = gr.c1_radius;
      gd.c2 = gr.c2;
      gd.c2_radius = gr.c2_radius;
      gd.stops = gr.space;
      _state.fill_style_data = gd;
   }

   void canvas::fill_rule(fill_rule_enum rule)
   {
      _state.fill_rule_val = (rule == fill_winding)
         ? vg::fill_rule::NonZero
         : vg::fill_rule::EvenOdd;
   }

   ///////////////////////////////////////////////////////////////////////////
   // Font
   ///////////////////////////////////////////////////////////////////////////
   void canvas::font(elements::font const& font_)
   {
      _state.font_file = font_.file();
      _state.font_family = font_.family();
      _state.font_size = font_.size();
   }

   void canvas::font(elements::font const& font_, float size)
   {
      font(font_);
      _state.font_size = size;
   }

   void canvas::font_size(float size)
   {
      _state.font_size = size;
   }

   void canvas::text_locale(std::string locale)
   {
      _state.text_locale = std::move(locale);
   }

   void canvas::letter_spacing(float scale)
   {
      _state.letter_spacing = scale;
   }

   ///////////////////////////////////////////////////////////////////////////
   // Text — dispatched through text_backend interface
   ///////////////////////////////////////////////////////////////////////////
   void canvas::fill_text(point p, char const* utf8)
   {
      fill_text(std::string_view(utf8), p);
   }

   void canvas::fill_text(std::string_view utf8_, point p)
   {
      if (utf8_.empty()) return;
      get_text_backend()->fill_text(*this, utf8_, p);
   }

   void canvas::stroke_text(point p, char const* utf8)
   {
      stroke_text(std::string_view(utf8), p);
   }

   void canvas::stroke_text(std::string_view utf8_, point p)
   {
      if (utf8_.empty()) return;
      get_text_backend()->stroke_text(*this, utf8_, p);
   }

   canvas::text_metrics canvas::measure_text(char const* utf8)
   {
      // 測定メモ化: limits() はツリー探索 (フォーカスナビ / refresh / レイアウト)
      // のたびに同じ文字列を測り直し、その都度シェーピングが走る。文字列 +
      // フォント状態をキーに結果を記憶して 2 回目以降を O(1) にする。
      // フォント登録は起動時に済む前提 (後から register_font しても既存エントリ
      // の測定値は既に描画に使われた値なので実害は薄い)。
      //
      // 上限を超えたら **古いものから 1/4 だけ捨てる**。 かつては全 clear して
      // いたが、 それだと跨いだ次のフレームで «まだ使っている文字列» まで全部
      // 測り直しになり、 1 フレームだけ跳ねる (実測: 定常 2.0ms に対し 3.1ms)。
      // 捨てる量を絞れば再計測は分散し、 崖が消える。
      auto const& s = get_state();
      std::string key;
      key.reserve(s.font_family.size() + s.font_file.size()
                  + s.text_locale.size() + std::strlen(utf8) + 40);
      key += s.font_family;
      key += '\x01';
      key += s.font_file;
      key += '\x01';
      char num[48];
      std::snprintf(num, sizeof(num), "%.3f|%.4f|", s.font_size, s.letter_spacing);
      key += num;
      key += s.text_locale;
      key += '\x01';
      key += utf8;

      struct metrics_entry
      {
         text_metrics  m;
         std::uint64_t last_use;
      };
      constexpr std::size_t max_entries = 4096;

      static std::unordered_map<std::string, metrics_entry> cache;
      static std::uint64_t use_clock = 0;

      auto it = cache.find(key);
      if (it != cache.end())
      {
         it->second.last_use = ++use_clock;
         return it->second.m;
      }

      auto m = get_text_backend()->measure_text(*this, utf8);
      if (cache.size() >= max_entries)
      {
         // 直近の使用が古い順に 1/4 を捨てる。 閾値は nth_element で求める
         // (全体のソートは不要)。 上限に達したときだけなので頻度は低い。
         std::vector<std::uint64_t> uses;
         uses.reserve(cache.size());
         for (auto const& kv : cache)
            uses.push_back(kv.second.last_use);
         auto const drop = uses.size() / 4;
         if (drop > 0)
         {
            std::nth_element(uses.begin(), uses.begin() + drop, uses.end());
            std::uint64_t const threshold = uses[drop];
            for (auto i = cache.begin(); i != cache.end(); )
            {
               if (i->second.last_use < threshold) i = cache.erase(i);
               else                                ++i;
            }
         }
         else
         {
            cache.clear();
         }
      }
      cache.emplace(std::move(key), metrics_entry{m, ++use_clock});
      return m;
   }

   canvas::font_metrics canvas::measure_font()
   {
      return get_text_backend()->measure_font(*this);
   }

   ///////////////////////////////////////////////////////////////////////////
   // Pixmaps
   ///////////////////////////////////////////////////////////////////////////
   void canvas::draw(pixmap const& pm, elements::rect src, elements::rect dest)
   {
      auto state_ = new_state();

      if (src.width() <= 0 || src.height() <= 0 ||
          dest.width() <= 0 || dest.height() <= 0)
         return;

#if ELEMENTS_USE_THORVG
      if (!pm.pixels() && !pm.picture())
         return;
#else
      if (!pm.pixels())
         return;
#endif

      if (soft_mode() && draw_picture_direct(pm, src, dest))
         return;
#if ELEMENTS_USE_THORVG

      auto* base = pm.picture();
      if (!base)
         return;

      auto* paint = base->duplicate();
      if (!paint)
         return;

      auto* pic = static_cast<tvg::Picture*>(paint);

      // The picture has pixel dimensions (pic_pw × pic_ph).
      // pixmap::size() returns logical coordinates: pixels * scale.
      // src is in logical coordinates (a sub-rect of the logical image).
      // We build a matrix that maps picture pixel-space → screen-space
      // such that the src region maps exactly onto dest.
      //
      // Logical coord → pixel coord: divide by scale
      // pixel (px,py) → screen: sx*px + tx, sy*py + ty
      //   where sx = scale * dest.width / src.width
      //         tx = dest.left - src.left * dest.width / src.width
      float scale = pm.scale();
      float sx = scale * dest.width()  / src.width();
      float sy = scale * dest.height() / src.height();
      float tx = dest.left - src.left * dest.width()  / src.width();
      float ty = dest.top  - src.top  * dest.height() / src.height();

      vg::matrix mat = {sx, 0, tx, 0, sy, ty, 0, 0, 1};
      pic->transform(detail::to_tvg(multiply(_state.matrix, mat)));

      // Clip to dest rectangle (in device coords), intersected with state clip
      auto& m = _state.matrix;
      auto tx_pt = [&m](float x, float y) -> vg::point {
         return {m.e11*x + m.e12*y + m.e13, m.e21*x + m.e22*y + m.e23};
      };
      // Transform dest corners to device space
      auto d0 = tx_pt(dest.left,  dest.top);
      auto d1 = tx_pt(dest.right, dest.top);
      auto d2 = tx_pt(dest.right, dest.bottom);
      auto d3 = tx_pt(dest.left,  dest.bottom);
      float cl = std::min({d0.x, d1.x, d2.x, d3.x});
      float ct = std::min({d0.y, d1.y, d2.y, d3.y});
      float cr = std::max({d0.x, d1.x, d2.x, d3.x});
      float cb = std::max({d0.y, d1.y, d2.y, d3.y});

      // Intersect with state clip if present
      if (_state.clip && !_state.clip->pts.empty())
      {
         auto& cm = _state.clip->transform;
         float ol = 1e30f, ot = 1e30f, or_ = -1e30f, ob = -1e30f;
         for (auto& pt : _state.clip->pts)
         {
            float x = cm.e11*pt.x + cm.e12*pt.y + cm.e13;
            float y = cm.e21*pt.x + cm.e22*pt.y + cm.e23;
            ol = std::min(ol, x); ot = std::min(ot, y);
            or_ = std::max(or_, x); ob = std::max(ob, y);
         }
         cl = std::max(cl, ol); ct = std::max(ct, ot);
         cr = std::min(cr, or_); cb = std::min(cb, ob);
         if (cr < cl) cr = cl;
         if (cb < ct) cb = ct;
      }

      auto* clip = tvg::Shape::gen();
      clip->appendRect(cl, ct, cr - cl, cb - ct);
      // Already in device coords — identity transform
      pic->clip(clip);

      // Group opacity (fade): multiply the picture's alpha by global_alpha.
      if (_state.global_alpha < 1.0f)
      {
         float ga = _state.global_alpha < 0.0f ? 0.0f : _state.global_alpha;
         pic->opacity(to_u8(ga));
      }

      _tvg_canvas->add(pic);
      _has_pending = true;
      note_pending(cl, ct, cr, cb);
#endif
   }

   ///////////////////////////////////////////////////////////////////////////
   // Save / Restore
   ///////////////////////////////////////////////////////////////////////////
   void canvas::save()
   {
      _state_stack.push(_state);
   }

   void canvas::restore()
   {
      if (!_state_stack.empty())
      {
         _state = _state_stack.top();
         _state_stack.pop();
      }
   }

   ///////////////////////////////////////////////////////////////////////////
   // Global alpha (group opacity)
   ///////////////////////////////////////////////////////////////////////////
   float canvas::global_alpha() const
   {
      return _state.global_alpha;
   }

   void canvas::global_alpha(float a)
   {
      if (a < 0.0f) a = 0.0f;
      if (a > 1.0f) a = 1.0f;
      _state.global_alpha = a;
   }
}}
