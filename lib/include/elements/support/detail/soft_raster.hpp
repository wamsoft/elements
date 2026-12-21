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

#include <elements/support/vector_types.hpp>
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

   // 画像 (前乗算 ARGB) を軸に沿って拡大縮小し、dw x dh の dst (透明で初期化済み) へ書く。
   // 画像の画素 (px, py) は dst の (ax * px + fx, ay * py + fy) に来る。取り方は ThorVG の SW に
   // 合わせる (拡大は双一次、0.5 倍未満の縮小は近傍の平均、縁は覆う面積で薄める)
   void scale_image(std::uint32_t const* src, int sw, int sh, int sstride,
                    float ax, float ay, float fx, float fy,
                    std::uint32_t* dst, int dw, int dh);

   // 画像を一般のアフィン変換 (回転・反転を含む) で描画先へ重ねる。inv は device 座標 →
   // 画像の画素座標の逆変換 (u = i11 x + i12 y + i13, v = i21 x + i22 y + i23)。
   // bounds は書く範囲 (device px、t.clip とも交わる)。ga は全体の不透明度 (0..255)
   void draw_image_affine(soft_target const& t, soft_rect const& bounds,
                          std::uint32_t const* src, int sw, int sh, int sstride,
                          float i11, float i12, float i13, float i21, float i22, float i23,
                          std::uint32_t ga);

   // グラデーション。位置 t (0..1 に詰める) を 256 段の色表 (前乗算 ARGB、不透明度込み) で引く。
   //   線形: device 画素 (x, y) の中心で t = gx*x + gy*y + g0
   //   放射: 画素の中心を逆行列 (i11..i23) で user 空間へ戻し、焦点の円 (fx, fy, fr) から外側の円
   //         (cx, cy, r) へ広がる円の列のどれに乗るか (2 点の円錐。焦点 = 中心・fr = 0 なら距離 / r)
   struct soft_gradient
   {
      bool radial = false;
      float gx = 0, gy = 0, g0 = 0;
      float i11 = 1, i12 = 0, i13 = 0, i21 = 0, i22 = 1, i23 = 0;
      float cx = 0, cy = 0, r = 0, fx = 0, fy = 0, fr = 0;
      std::uint32_t lut[256] = {};

      // 放射の位置 (user 座標)。どの円にも乗らない点は 0
      float radial_t(float ux, float uy) const;

      // device 座標 (x, y) (画素の中心なら +0.5) の色 (前乗算 ARGB)
      std::uint32_t at(float x, float y) const
      {
         float tv;
         if (radial)
            tv = radial_t(i11 * x + i12 * y + i13, i21 * x + i22 * y + i23);
         else
            tv = gx * x + gy * y + g0;
         const int i = tv <= 0.0f ? 0 : tv >= 1.0f ? 255 : int(tv * 255.0f + 0.5f);
         return lut[i];
      }

      std::vector<float> key;   // 色表を作ったときの止めと不透明度 (同じなら作り直さない)
   };

   class soft_raster
   {
   public:
      // path を matrix で device 座標へ移して塗る。
      // rgba は前乗算前の 8bit (a は global alpha 込み)。
      // even_odd = true なら偶奇規則 (重なりが偶数回の所は塗らない)、false なら非ゼロ規則。
      void fill(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                vg::point const* pts, std::size_t npts, vg::matrix const& m,
                std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a,
                bool even_odd = false);

      // グラデーションで塗る
      void fill(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                vg::point const* pts, std::size_t npts, vg::matrix const& m,
                soft_gradient const& grad, bool even_odd = false);

      // 太さ width (user 単位) の線。
      void stroke(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                  vg::point const* pts, std::size_t npts, vg::matrix const& m, float width,
                  std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a);

      // グラデーションの線
      void stroke(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                  vg::point const* pts, std::size_t npts, vg::matrix const& m, float width,
                  soft_gradient const& grad);

   private:
      struct pt { float x, y; };
      struct subpath { std::vector<pt> p; bool closed = false; };

      void flatten(vg::path_command const* cmds, std::size_t ncmds,
                   vg::point const* pts, std::size_t npts, vg::matrix const& m);
      void add_polygon(std::vector<pt> const& poly, bool force_ccw);
      bool stroke_contour(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw);
      void stroke_quads(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw);
      bool fill_axis_rect(soft_target const& t, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                          std::uint8_t a);
      void render(soft_target const& t, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                  std::uint8_t a);
      void accumulate_line(pt p0, pt p1);
      void accumulate_local(pt p0, pt p1);

      bool _even_odd = false;                 // 塗る間だけ (線は常に非ゼロ)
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
