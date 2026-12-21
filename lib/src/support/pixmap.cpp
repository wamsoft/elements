/*=============================================================================
   Copyright (c) 2016-2023 Joel de Guzman

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#include <elements/support/pixmap.hpp>
#include <elements/support/resource_loader.hpp>
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <elements/support/detail/stb_image.h>
#include <infra/assert.hpp>
#include <infra/filesystem.hpp>

#include <algorithm>
#include <string>
#include <vector>

#if ELEMENTS_USE_THORVG
#include <thorvg.h>
#endif

namespace cycfi { namespace elements
{
   namespace
   {
      std::string lower_ext(fs::path const& path)
      {
         auto ext = path.extension().string();
         if (!ext.empty() && ext.front() == '.')
            ext.erase(ext.begin());
         std::transform(ext.begin(), ext.end(), ext.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
         return ext;
      }

#if ELEMENTS_USE_THORVG
      // Build a tvg::Picture from in-memory image bytes. mimeType examples:
      // "png", "jpg", "svg". Returns nullptr on failure.
      tvg::Picture* load_picture_from_memory(
         std::uint8_t const* data, std::size_t size,
         std::string const& mime, int& out_w, int& out_h)
      {
         auto* pic = tvg::Picture::gen();
         if (!pic)
            return nullptr;

         if (pic->load(
                reinterpret_cast<char const*>(data),
                static_cast<uint32_t>(size),
                mime.c_str(), nullptr, /*copy=*/true) == tvg::Result::Success)
         {
            float fw = 0, fh = 0;
            pic->size(&fw, &fh);
            out_w = std::max(0, int(fw));
            out_h = std::max(0, int(fh));
            return pic;
         }

         tvg::Paint::rel(pic);
         return nullptr;
      }

#endif

      // ThorVG の PREMULTIPLY と同じ式 (ThorVG 経路と画素を揃える)
      inline std::uint32_t premultiply(std::uint32_t c)
      {
         const std::uint32_t a = c >> 24;
         if (a == 255) return c;
         return (c & 0xff000000) + ((((c >> 8) & 0xff) * a) & 0xff00)
              + ((((c & 0x00ff00ff) * a) >> 8) & 0x00ff00ff);
      }

      // Decode raster bytes with stb_image into premultiplied ARGB8888.
      bool decode_via_stbi(std::uint8_t const* data, std::size_t size,
                           std::vector<std::uint32_t>& out, int& out_w, int& out_h)
      {
         int w = 0, h = 0, comp = 0;
         uint8_t* src_data = stbi_load_from_memory(
            data, static_cast<int>(size), &w, &h, &comp, 4);
         if (!src_data)
            return false;

         out.resize(std::size_t(w) * std::size_t(h));
         uint32_t* dest = out.data();
         uint8_t const* src = src_data;
         for (std::size_t i = 0, n = out.size(); i < n; ++i, src += 4)
            *dest++ = premultiply((uint32_t(src[3]) << 24) | (uint32_t(src[0]) << 16) |
                                  (uint32_t(src[1]) << 8) | uint32_t(src[2]));
         stbi_image_free(src_data);
         out_w = w;
         out_h = h;
         return true;
      }

      bool is_vector_ext(std::string const& ext)
      {
         return ext == "svg" || ext == "json" || ext == "lot";
      }
   }

   namespace
   {
      std::shared_ptr<vector_image_rasterizer>& vector_rasterizer_slot()
      {
         static std::shared_ptr<vector_image_rasterizer> r;
         return r;
      }
      float& vector_oversample_slot()
      {
         static float k = 2.0f;
         return k;
      }
   }

   void set_vector_image_rasterizer(std::shared_ptr<vector_image_rasterizer> r)
   {
      vector_rasterizer_slot() = std::move(r);
   }

   std::shared_ptr<vector_image_rasterizer> get_vector_image_rasterizer()
   {
      return vector_rasterizer_slot();
   }

   bool vector_images_available()
   {
      auto const& r = vector_rasterizer_slot();
#if ELEMENTS_USE_THORVG
      return !r || r->available();   // 描き手が無ければ ThorVG で読む
#else
      return r && r->available();
#endif
   }

   void vector_image_oversample(float k)
   {
      if (k > 0.0f)
         vector_oversample_slot() = k;
   }

   float vector_image_oversample()
   {
      return vector_oversample_slot();
   }

   pixmap::pixmap(point size, float scale_)
    : _width(int(size.x))
    , _height(int(size.y))
    , _scale(scale_)
   {
      // Empty (transparent) pixels
      if (_width > 0 && _height > 0)
         set_pixels(std::vector<std::uint32_t>(std::size_t(_width) * _height, 0u), _width, _height);
      else
         _width = _height = 0;
   }

   pixmap::pixmap(fs::path const& path, float scale_)
    : _scale(scale_)
   {
      std::string name = path.string();

      // Pixels registered by the host as-is: build the picture directly,
      // no codec involved.
      if (auto raw = get_resource_loader().read_raw(name))
      {
         if (raw->width <= 0 || raw->height <= 0 ||
             raw->pixels.size() < std::size_t(raw->width) * std::size_t(raw->height))
            throw failed_to_load_pixmap{"Invalid raw image: " + name};

         // Premultiplied pixels are referenced as they are (kept alive by
         // _raw); straight-alpha ones are premultiplied into our own copy.
         if (raw->premultiplied)
         {
            _width = raw->width;
            _height = raw->height;
            _px = raw->pixels.data();
            _raw = std::move(raw);
         }
         else
         {
            std::vector<std::uint32_t> px(raw->pixels.begin(),
               raw->pixels.begin() + std::size_t(raw->width) * std::size_t(raw->height));
            for (auto& c : px)
               c = premultiply(c);
            set_pixels(std::move(px), raw->width, raw->height);
         }
         return;
      }

      auto bytes = get_resource_loader().read(name);
      if (bytes.empty())
         throw failed_to_load_pixmap{"File does not exist: " + name};

      std::string mime = lower_ext(path);

      // Raster images are decoded into our own premultiplied pixels (no
      // renderer involved); vector images (and raster formats stb_image does
      // not know) stay as a ThorVG picture.
      int w = 0, h = 0;
      if (is_vector_ext(mime))
      {
         if (auto r = vector_rasterizer_slot())
         {
            // The host draws vector images: once, at the oversampled size.
            // logical size = pixels * _scale = natural size * scale_
            const float k = vector_oversample_slot();
            std::vector<std::uint32_t> px;
            float nw = 0, nh = 0;
            if (!r->available() ||
                !r->rasterize(bytes.data(), bytes.size(), mime, k, px, w, h, nw, nh) ||
                w <= 0 || h <= 0 || px.size() < std::size_t(w) * std::size_t(h))
               throw failed_to_load_pixmap{"Vector image is not supported here: " + name};
            set_pixels(std::move(px), w, h);
            // keep the logical size exactly natural * scale_ despite rounding up
            _scale = nw > 0 ? scale_ * nw / float(w) : scale_ / k;
            return;
         }
      }
      else
      {
         std::vector<std::uint32_t> px;
         if (decode_via_stbi(bytes.data(), bytes.size(), px, w, h))
         {
            set_pixels(std::move(px), w, h);
            return;
         }
      }

#if ELEMENTS_USE_THORVG
      if (auto* pic = load_picture_from_memory(bytes.data(), bytes.size(), mime, w, h))
      {
         _width = w;
         _height = h;
         _picture = pic;
         return;
      }
#else
      if (is_vector_ext(mime))
         throw failed_to_load_pixmap{"Vector image is not supported here: " + name};
#endif

      // Both decoders failing does not only mean bad data: a large atlas needs
      // one contiguous RGBA buffer (tens of MB), and that allocation can fail on
      // a heap that has been running for hours.  stb_image reports "outofmem" in
      // that case, so pass its reason through -- without it the log blames the
      // image data and the real cause stays hidden.
      const char* why = stbi_failure_reason();
      throw failed_to_load_pixmap{
         "Failed to decode pixmap: " + name
         + " (" + std::to_string(bytes.size()) + " bytes, ext '" + mime + "', "
         + (why ? why : "no reason reported") + ")"};
   }

   pixmap::~pixmap()
   {
      release_picture();
   }

   extent pixmap::size() const
   {
      // Cairo uses device_scale = 1/scale, and size = pixels / device_scale = pixels * scale
      return {
         float(_width) * _scale,
         float(_height) * _scale
      };
   }

   float pixmap::scale() const
   {
      return _scale;
   }

   void pixmap::scale(float val)
   {
      _scale = val;
   }

   void pixmap::release_picture()
   {
#if ELEMENTS_USE_THORVG
      if (_picture)
      {
         tvg::Paint::rel(_picture);
         _picture = nullptr;
      }
      // Only after the picture is gone: it may reference these pixels.
      _raw.reset();
      _own.reset();
      _px = nullptr;
#endif
   }

#if ELEMENTS_USE_THORVG
   tvg::Picture* pixmap::picture() const
   {
      if (!_picture && _px && _width > 0 && _height > 0)
      {
         // Premultiplied pixels are never written by the renderer: reference them.
         auto* pic = tvg::Picture::gen();
         if (pic && pic->load(const_cast<std::uint32_t*>(_px), _width, _height,
               tvg::ColorSpace::ARGB8888, /*copy=*/false) == tvg::Result::Success)
            _picture = pic;
         else if (pic)
            tvg::Paint::rel(pic);
      }
      return _picture;
   }
#endif

   std::shared_ptr<void const> pixmap::pixel_owner() const
   {
      if (_own) return _own;
      return _raw;
   }

   void pixmap::set_pixels(std::vector<std::uint32_t>&& px, int w, int h)
   {
      release_picture();
      _own = std::make_shared<std::vector<std::uint32_t>>(std::move(px));
      _px = _own->data();
      _width = w;
      _height = h;
   }

#if ELEMENTS_USE_THORVG
   void pixmap::set_picture(tvg::Picture* pic)
   {
      release_picture();
      _picture = pic;
      if (pic)
      {
         float fw = 0, fh = 0;
         pic->size(&fw, &fh);
         _width = std::max(0, int(fw));
         _height = std::max(0, int(fh));
      }
      else
      {
         _width = 0;
         _height = 0;
      }
   }
#endif

   ////////////////////////////////////////////////////////////////////////////
   // pixmap_context implementation
   ////////////////////////////////////////////////////////////////////////////
   pixmap_context::pixmap_context(pixmap& pm)
    : _target(&pm)
    , _width(pm._width)
    , _height(pm._height)
   {
      if (_width <= 0 || _height <= 0)
         return;

      _buffer.resize(std::size_t(_width) * _height, 0);

      // Start from the existing content
      if (pm._px)
         std::copy(pm._px, pm._px + _buffer.size(), _buffer.begin());
#if ELEMENTS_USE_THORVG
      else if (auto* pic = pm.picture())
      {
         if (auto* cv = canvas())
         {
            if (auto* dup = pic->duplicate())
            {
               cv->add(dup);
               cv->update();
               cv->draw(true);
               cv->sync();
               cv->remove();
            }
         }
      }
#endif
   }

#if ELEMENTS_USE_THORVG
   tvg::SwCanvas* pixmap_context::canvas() const
   {
      if (!_canvas && !_buffer.empty())
      {
         _canvas = tvg::SwCanvas::gen();
         if (_canvas)
            _canvas->target(const_cast<uint32_t*>(_buffer.data()), _width, _width, _height,
                            tvg::ColorSpace::ARGB8888);
      }
      return _canvas;
   }
#endif

   pixmap_context::~pixmap_context()
   {
      flush();
#if ELEMENTS_USE_THORVG
      if (_canvas)
         delete _canvas;
#endif
   }

   pixmap_context::pixmap_context(pixmap_context&& rhs) noexcept
    : _target(rhs._target)
    , _buffer(std::move(rhs._buffer))
#if ELEMENTS_USE_THORVG
    , _canvas(rhs._canvas)
#endif
    , _width(rhs._width)
    , _height(rhs._height)
   {
      rhs._target = nullptr;
#if ELEMENTS_USE_THORVG
      rhs._canvas = nullptr;
#endif
      rhs._width = 0;
      rhs._height = 0;
   }

   pixmap_context& pixmap_context::operator=(pixmap_context&& rhs) noexcept
   {
      if (this != &rhs)
      {
         flush();
#if ELEMENTS_USE_THORVG
         if (_canvas)
            delete _canvas;
         _canvas = rhs._canvas;
         rhs._canvas = nullptr;
#endif

         _target = rhs._target;
         _buffer = std::move(rhs._buffer);
         _width = rhs._width;
         _height = rhs._height;

         rhs._target = nullptr;
         rhs._width = 0;
         rhs._height = 0;
      }
      return *this;
   }

   void pixmap_context::flush()
   {
      if (!_target || _buffer.empty())
         return;

#if ELEMENTS_USE_THORVG
      // Finalize any pending drawing made through canvas()
      if (_canvas)
      {
         _canvas->update();
         _canvas->draw(false);
         _canvas->sync();
      }
#endif

      _target->set_pixels(std::vector<uint32_t>(_buffer), _width, _height);

      // Clear state to prevent double-flush
      _target = nullptr;
   }
}}
