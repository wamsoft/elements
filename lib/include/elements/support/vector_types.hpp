/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_VECTOR_TYPES_DEC_21_2026)
#define ELEMENTS_VECTOR_TYPES_DEC_21_2026

#include <cstdint>

// ThorVG を使うか (1 = 使う、既定)。0 にすると ThorVG 無しでビルドでき、図形と画像は
// 自前の描画 (soft raster) だけで描く。そのときホストは文字の描き手 (text_backend)・
// 字形の配置 (glyph_layout_backend)・フォント (font_backend) を差し込むこと
// (ThorVG 版の既定の実装が無い)。ベクタ画像 (SVG) は vector_image_rasterizer を
// 差し込んだときだけ読める。CMake の ELEMENTS_USE_THORVG で決める。
#if !defined(ELEMENTS_USE_THORVG)
# define ELEMENTS_USE_THORVG 1
#endif

// canvas の状態と path に使う型。描画エンジン (ThorVG) の型を公開 API に出さないための
// 自前の型で、ThorVG の同名の型と並びと値を揃えてある (ThorVG へ渡すときは変換するだけ)。
namespace cycfi { namespace elements { namespace vg
{
   // 2D のアフィン変換 (3x3 の行優先。x' = e11*x + e12*y + e13, y' = e21*x + e22*y + e23)
   struct matrix
   {
      float e11, e12, e13;
      float e21, e22, e23;
      float e31, e32, e33;
   };

   struct point
   {
      float x;
      float y;
   };

   // path の命令。点の数: close 0 / move_to 1 / line_to 1 / cubic_to 3
   enum class path_command : std::uint8_t
   {
      Close = 0,
      MoveTo,
      LineTo,
      CubicTo
   };

   enum class fill_rule : std::uint8_t
   {
      NonZero = 0,
      EvenOdd
   };
}}}

#endif
