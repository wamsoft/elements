/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_SOFT_RASTER_HPP)
#define ELEMENTS_SOFT_RASTER_HPP

// 図形を ThorVG を通さず CPU で直接塗る小さなラスタライザ (試作)。
//
// canvas が使う範囲だけ: 直線と 3 次ベジェの path を折れ線にし、非ゼロの
// 塗り (被覆率の積算) と、太さだけの線 (角は面取り、線端は四角 = ThorVG の
// 既定と同じ) を、単色で ARGB8888 (前乗算) のバッファへ合成する。
// 切り抜きは軸に沿った矩形だけ (canvas のクリップがそれしか持たないため)。

#include <thorvg.h>
#include <cstdint>
#include <vector>

namespace cycfi::elements::detail
{
   struct soft_rect
   {
      int x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // [x0, x1) x [y0, y1)
      bool empty() const { return x1 <= x0 || y1 <= y0; }
   };

   struct soft_target
   {
      std::uint32_t* pixels = nullptr;      // ARGB8888 前乗算
      int width = 0, height = 0, stride = 0;   // stride は画素単位
      soft_rect clip;                         // 書いてよい範囲 (device px)
      // 中身をゼロとみなす範囲 (遅らせたクリア、canvas::defer_clear)。空でなければ
      // 単色の fill がこの範囲のクリアも兼ねる (ゼロへの合成は色をそのまま書くのと同じ
      // なので、読まずに書くだけで済む)。fill 以外には渡さない
      soft_rect zero;
   };

   // 範囲をゼロで埋める (stride は t のもの)
   void clear_rect(soft_target const& t, soft_rect const& r);

   // 前乗算 ARGB の区間合成 (source-over)。x86 は SSE2、ARM は NEON、ほかは整数演算。
   // 丸めは (x*k + 128 + ((x*k + 128) >> 8)) >> 8 = x*k/255 の四捨五入で、どの経路も同じ結果。
   //   blend_solid_span:  同じ色 src (前乗算済み) を n 画素に重ねる
   //   blend_premul_span: 画素ごとの src を重ねる。ga (0..255) は src 全体に掛ける不透明度
   void blend_solid_span(std::uint32_t* dst, int n, std::uint32_t src);
   void blend_premul_span(std::uint32_t* dst, std::uint32_t const* src, int n, std::uint32_t ga = 255);

   // 線形グラデーション: device 画素 (x, y) の中心での位置 t = gx*x + gy*y + g0 (0..1 に詰める)
   // を 256 段の色表 (前乗算 ARGB、不透明度込み) で引く
   struct soft_gradient
   {
      float gx = 0, gy = 0, g0 = 0;
      std::uint32_t lut[256] = {};
   };

   class soft_raster
   {
   public:
      // path (ThorVG の命令列) を matrix で device 座標へ移して塗る。
      // rgba は前乗算前の 8bit (a は global alpha 込み)。
      void fill(soft_target const& t, tvg::PathCommand const* cmds, std::size_t ncmds,
                tvg::Point const* pts, std::size_t npts, tvg::Matrix const& m,
                std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a);

      // 線形グラデーションで塗る
      void fill(soft_target const& t, tvg::PathCommand const* cmds, std::size_t ncmds,
                tvg::Point const* pts, std::size_t npts, tvg::Matrix const& m,
                soft_gradient const& grad);

      // 太さ width (user 単位) の線。
      void stroke(soft_target const& t, tvg::PathCommand const* cmds, std::size_t ncmds,
                  tvg::Point const* pts, std::size_t npts, tvg::Matrix const& m, float width,
                  std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a);

   private:
      struct pt { float x, y; };
      struct subpath { std::vector<pt> p; bool closed = false; };

      void flatten(tvg::PathCommand const* cmds, std::size_t ncmds,
                   tvg::Point const* pts, std::size_t npts, tvg::Matrix const& m);
      void add_polygon(std::vector<pt> const& poly, bool force_ccw);
      bool stroke_contour(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw);
      void stroke_quads(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw);
      bool fill_axis_rect(soft_target const& t, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                          std::uint8_t a);
      void render(soft_target const& t, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                  std::uint8_t a);
      void accumulate_line(pt p0, pt p1);

      soft_gradient const* _grad = nullptr;   // 塗る間だけ指す (null = 単色)
      std::vector<subpath> _subs;
      std::vector<pt> _edges;       // 2 点ずつ (始点, 終点)
      std::vector<pt> _sp, _nrm, _cl, _cr;   // 線の作業用 (使い回す)
      std::vector<float> _acc;
      std::vector<int> _rmin, _rmax;          // 行ごとの積算の範囲
      std::vector<std::uint64_t> _mask;       // 積算を書いた列の印 (行ごとに _mw 語)
      int _mw = 0;
      int _rx = 0, _ry = 0, _rw = 0, _rh = 0;   // 積算領域 (device px)
      float _bx0, _by0, _bx1, _by1;             // 外接矩形
   };
}

#endif
