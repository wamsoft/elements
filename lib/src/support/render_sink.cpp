/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#include <elements/support/render_sink.hpp>
#include <algorithm>

namespace cycfi::elements
{
   soft_render_sink::soft_render_sink(std::uint32_t* pixels, int width, int height,
                                      int stride, bool paths)
    : _pixels(pixels)
    , _width(width)
    , _height(height)
    , _stride(stride)
    , _paths(paths)
   {
   }

   detail::soft_target soft_render_sink::target(detail::soft_rect const& clip) const
   {
      detail::soft_target t;
      t.pixels = _pixels;
      t.width = _width;
      t.height = _height;
      t.stride = _stride;
      t.clip = {std::max(clip.x0, 0), std::max(clip.y0, 0),
                std::min(clip.x1, _width), std::min(clip.y1, _height)};
      return t;
   }

   bool soft_render_sink::fill(path_ref const& path, vg::matrix const& m, paint const& p,
                               bool even_odd, detail::soft_rect const& clip)
   {
      if (!_paths)
         return false;
      const auto t = target(clip);
      if (t.clip.empty())
         return true;
      if (p.gradient)
         _rs.fill(t, path.cmds, path.ncmds, path.pts, path.npts, m, *p.gradient, even_odd);
      else
         _rs.fill(t, path.cmds, path.ncmds, path.pts, path.npts, m, p.r, p.g, p.b, p.a, even_odd);
      return true;
   }

   bool soft_render_sink::stroke(path_ref const& path, vg::matrix const& m, float width,
                                 paint const& p, detail::soft_rect const& clip)
   {
      if (!_paths)
         return false;
      const auto t = target(clip);
      if (t.clip.empty())
         return true;
      if (p.gradient)
         _rs.stroke(t, path.cmds, path.ncmds, path.pts, path.npts, m, width, *p.gradient);
      else
         _rs.stroke(t, path.cmds, path.ncmds, path.pts, path.npts, m, width, p.r, p.g, p.b, p.a);
      return true;
   }

   void soft_render_sink::draw_bitmap(std::uint32_t const* pixels, int w, int h, int stride,
                                      int x, int y)
   {
      const int x0 = std::max(x, 0), y0 = std::max(y, 0);
      const int x1 = std::min(x + w, _width), y1 = std::min(y + h, _height);
      if (x0 >= x1 || y0 >= y1)
         return;
      for (int yy = y0; yy < y1; ++yy)
         detail::blend_premul_span(_pixels + std::size_t(yy) * _stride + x0,
                                   pixels + std::size_t(yy - y) * stride + (x0 - x), x1 - x0);
   }

   bool soft_render_sink::draw_image(std::uint64_t, std::uint32_t const* pixels, int w, int h,
                                     int stride, int x, int y, std::uint8_t alpha,
                                     detail::soft_rect const& clip)
   {
      if (!_paths)
         return false;   // bitmap: 全部画像の経路 (draw_bitmap) で確かめる
      const int x0 = std::max({x, clip.x0, 0}), y0 = std::max({y, clip.y0, 0});
      const int x1 = std::min({x + w, clip.x1, _width}), y1 = std::min({y + h, clip.y1, _height});
      for (int yy = y0; yy < y1; ++yy)
         detail::blend_premul_span(_pixels + std::size_t(yy) * _stride + x0,
                                   pixels + std::size_t(yy - y) * stride + (x0 - x), x1 - x0, alpha);
      return true;
   }

   void soft_render_sink::clear(detail::soft_rect const& r)
   {
      detail::soft_target t;
      t.pixels = _pixels;
      t.width = _width;
      t.height = _height;
      t.stride = _stride;
      detail::clear_rect(t, {std::max(r.x0, 0), std::max(r.y0, 0),
                             std::min(r.x1, _width), std::min(r.y1, _height)});
   }
}
