/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_DETAIL_TVG_CONVERT_DEC_21_2026)
#define ELEMENTS_DETAIL_TVG_CONVERT_DEC_21_2026

// 自前の型 (vector_types.hpp) を ThorVG の型にする。ThorVG で描く経路だけが使う。
#include <elements/support/vector_types.hpp>
#include <thorvg.h>

namespace cycfi { namespace elements { namespace detail
{
   inline tvg::Matrix to_tvg(vg::matrix const& m)
   {
      return {m.e11, m.e12, m.e13, m.e21, m.e22, m.e23, m.e31, m.e32, m.e33};
   }

   // 並びと値を揃えてあるので、命令の列はそのまま読み替えられる
   static_assert(sizeof(vg::path_command) == sizeof(tvg::PathCommand));
   static_assert(int(vg::path_command::CubicTo) == int(tvg::PathCommand::CubicTo));
   static_assert(sizeof(vg::point) == sizeof(tvg::Point));

   inline tvg::PathCommand const* to_tvg(vg::path_command const* p)
   {
      return reinterpret_cast<tvg::PathCommand const*>(p);
   }

   inline tvg::Point const* to_tvg(vg::point const* p)
   {
      return reinterpret_cast<tvg::Point const*>(p);
   }

   inline tvg::FillRule to_tvg(vg::fill_rule r)
   {
      return r == vg::fill_rule::EvenOdd ? tvg::FillRule::EvenOdd : tvg::FillRule::NonZero;
   }
}}}

#endif
