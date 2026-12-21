/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_RENDER_SINK_HPP)
#define ELEMENTS_RENDER_SINK_HPP

// 描画命令の受け口 (render_sink)。
//
// canvas は通常、自分の画素バッファへ CPU で直接塗る (soft_raster)。受け口を
// canvas::render_sink() で差し込むと、図形の塗り・線・クリアを先に受け口へ渡す。
// 受け口が描けない (false を返した) 命令は canvas が CPU で小さな画像に描き、
// draw_bitmap で渡し直すので、どんな絵でも受け口へ届く。文字のように描画先へ
// 直接書く側 (canvas::begin_direct を使う text backend など) も同じく画像として届く。
//
// 用途: ホストが GPU で描く (受け口が 2D メッシュなどに変換する) 場合の差し込み口。
// 受け口が全部 false を返しても、draw_bitmap と clear さえ実装すれば正しく描ける。
//
// 座標はすべて描画先の画素 (device px)。clip は書いてよい範囲で、受け口は
// その外へ書いてはいけない。命令は呼ばれた順に重ねる (source-over、前乗算 ARGB)。

#include <elements/support/vector_types.hpp>
#include <elements/support/detail/soft_raster.hpp>
#include <cstddef>
#include <cstdint>

namespace cycfi::elements
{
   class render_sink
   {
   public:

      // パス (canvas に積んだ形のまま。点は user 座標で、matrix で device へ移す)
      struct path_ref
      {
         vg::path_command const* cmds = nullptr;
         std::size_t ncmds = 0;
         vg::point const* pts = nullptr;
         std::size_t npts = 0;
      };

      // 塗り方。gradient が null なら単色 (r, g, b, a は前乗算前の 8bit で、a は
      // canvas の global alpha 込み)。gradient は device 画素で引ける形 (色表は
      // 前乗算・不透明度込み。soft_gradient 参照)
      struct paint
      {
         std::uint8_t r = 0, g = 0, b = 0, a = 0;
         detail::soft_gradient const* gradient = nullptr;
      };

      virtual           ~render_sink() = default;

      // 塗り。描けなければ false (canvas が画像にして draw_bitmap で渡し直す)
      virtual bool      fill(path_ref const& path, vg::matrix const& m, paint const& p,
                             bool even_odd, detail::soft_rect const& clip) = 0;

      // 太さ width (user 単位) の線。描けなければ false
      virtual bool      stroke(path_ref const& path, vg::matrix const& m, float width,
                               paint const& p, detail::soft_rect const& clip) = 0;

      // 前乗算 ARGB の画像を (x, y) に重ねる。pixels は w x h (stride は画素単位)。
      // 画像の範囲は clip の内側に収めてある
      virtual void      draw_bitmap(std::uint32_t const* pixels, int w, int h, int stride,
                                    int x, int y) = 0;

      // 範囲を透明 (0) にする (重ねるのではなく置き換える)
      virtual void      clear(detail::soft_rect const& r) = 0;

      // 中身の変わらない画像 (前乗算 ARGB、stride は画素数) を (x, y) に重ねる。id は
      // 呼び出し側が付ける 0 以外の番号で、同じ id は必ず同じ画素 (使い回さない)。受け口は
      // id で覚えておけば次からは画素を受け取り直さなくてよい (GPU のテクスチャに置いた
      // ままにする等)。alpha は全体に掛ける不透明度、clip は書いてよい device 矩形。
      // false を返すと呼び出し側が自分で描く (canvas::begin_direct の経路)。既定は false
      virtual bool      draw_image(std::uint64_t id, std::uint32_t const* pixels, int w, int h,
                                   int stride, int x, int y, std::uint8_t alpha,
                                   detail::soft_rect const& clip)
      {
         (void)id; (void)pixels; (void)w; (void)h; (void)stride; (void)x; (void)y;
         (void)alpha; (void)clip;
         return false;
      }
   };

   // 画素バッファへ CPU で描く受け口 (canvas が受け口無しで描くのと同じ結果になる)。
   // 受け口の経路を確かめるためのもの。paths = false にすると図形も全部 false を
   // 返し、全部を画像の経路 (draw_bitmap) で描く
   class soft_render_sink : public render_sink
   {
   public:

                        soft_render_sink(std::uint32_t* pixels, int width, int height,
                                         int stride, bool paths = true);

      bool              fill(path_ref const& path, vg::matrix const& m, paint const& p,
                             bool even_odd, detail::soft_rect const& clip) override;
      bool              stroke(path_ref const& path, vg::matrix const& m, float width,
                               paint const& p, detail::soft_rect const& clip) override;
      void              draw_bitmap(std::uint32_t const* pixels, int w, int h, int stride,
                                    int x, int y) override;
      void              clear(detail::soft_rect const& r) override;
      bool              draw_image(std::uint64_t id, std::uint32_t const* pixels, int w, int h,
                                   int stride, int x, int y, std::uint8_t alpha,
                                   detail::soft_rect const& clip) override;

   private:

      detail::soft_target target(detail::soft_rect const& clip) const;

      std::uint32_t*    _pixels;
      int               _width, _height, _stride;
      bool              _paths;
      detail::soft_raster _rs;
   };
}

#endif
