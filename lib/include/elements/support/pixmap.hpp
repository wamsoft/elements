/*=============================================================================
   Copyright (c) 2016-2023 Joel de Guzman

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#if !defined(ELEMENTS_PIXMAP_SEPTEMBER_5_2016)
#define ELEMENTS_PIXMAP_SEPTEMBER_5_2016

#include <vector>
#include <memory>
#include <string>
#include <cstdint>
#include <elements/support/point.hpp>
#include <infra/filesystem.hpp>
#include <stdexcept>
#include <elements/support/vector_types.hpp>

#if ELEMENTS_USE_THORVG
namespace tvg { struct Picture; struct SwCanvas; }
#endif

namespace cycfi { namespace elements
{
   class canvas;
   struct raw_image;

   ////////////////////////////////////////////////////////////////////////////
   // Pixmaps
   ////////////////////////////////////////////////////////////////////////////
   struct failed_to_load_pixmap : std::runtime_error
   {
      using std::runtime_error::runtime_error;
   };

   class pixmap
   {
   public:

      explicit          pixmap(point size, float scale = 1);
      explicit          pixmap(fs::path const& path, float scale = 1);
                        pixmap(pixmap const& rhs) = delete;
                        pixmap(pixmap&& rhs);
                        ~pixmap();

      pixmap&           operator=(pixmap const& rhs) = delete;
      pixmap&           operator=(pixmap&& rhs);

      extent            size() const;
      float             scale() const;
      void              scale(float val);

      int               pixel_width() const  { return _width; }
      int               pixel_height() const { return _height; }

      // Premultiplied ARGB8888 pixels (pixel_width() x pixel_height(), packed),
      // or null for a pixmap that only exists as a vector picture (SVG).
      std::uint32_t const* pixels() const { return _px; }
      // Keeps pixels() alive (for caches keyed by the pixel address)
      std::shared_ptr<void const> pixel_owner() const;

   private:

      friend class canvas;
      friend class pixmap_context;

#if ELEMENTS_USE_THORVG
      // The ThorVG picture for the ThorVG drawing path. Raster pixmaps create it
      // lazily over pixels() (no copy); vector pixmaps (SVG) hold one from load.
      tvg::Picture*     picture() const;
      void              set_picture(tvg::Picture* pic);
      mutable tvg::Picture* _picture = nullptr;
#endif
      void              release_picture();
      void              set_pixels(std::vector<std::uint32_t>&& px, int w, int h);

      // Pixels: owned (_own) or host-provided premultiplied ones (_raw).
      std::shared_ptr<std::vector<std::uint32_t>> _own;
      std::shared_ptr<raw_image const> _raw;
      std::uint32_t const* _px = nullptr;
      int               _width = 0;
      int               _height = 0;
      float             _scale = 1.0f;
   };

   using pixmap_ptr = std::shared_ptr<pixmap>;

   ////////////////////////////////////////////////////////////////////////////
   // Vector images (SVG) through the host.
   //
   // Without a host rasterizer, pixmap loads vector images with ThorVG.
   // A host that wants to decide how (or whether) vector images are drawn
   // installs a vector_image_rasterizer: from then on every vector image is
   // turned into pixels by it once, at load time, and ThorVG is never used for
   // them. If the rasterizer cannot draw the image, loading fails.
   ////////////////////////////////////////////////////////////////////////////
   class vector_image_rasterizer
   {
   public:
      virtual           ~vector_image_rasterizer() = default;

      // Whether vector images can be drawn at all right now.
      virtual bool      available() const = 0;

      // Draw `data` (a file of type `ext`, lower case without the dot) at
      // `scale` times its natural size into premultiplied ARGB8888 pixels
      // (`w` x `h`, packed). Also report the natural size.
      virtual bool      rasterize(std::uint8_t const* data, std::size_t size,
                                  std::string const& ext, float scale,
                                  std::vector<std::uint32_t>& pixels, int& w, int& h,
                                  float& natural_w, float& natural_h) = 0;
   };

   void              set_vector_image_rasterizer(std::shared_ptr<vector_image_rasterizer> r);
   std::shared_ptr<vector_image_rasterizer> get_vector_image_rasterizer();

   // True when vector images can be loaded (always true without a host rasterizer).
   bool              vector_images_available();

   // Resolution a host rasterizer draws vector images at, relative to their
   // natural size (default 2: crisp up to 2x on screen).
   void              vector_image_oversample(float k);
   float             vector_image_oversample();

   ////////////////////////////////////////////////////////////////////////////
   // pixmap_context allows drawing into a pixmap using tvg::SwCanvas.
   // Call flush() to commit changes to the target pixmap.
   // Destructor automatically calls flush().
   ////////////////////////////////////////////////////////////////////////////
   class pixmap_context
   {
   public:

      explicit          pixmap_context(pixmap& pm);
                        ~pixmap_context();
                        pixmap_context(pixmap_context&& rhs) noexcept;

      pixmap_context&   operator=(pixmap_context&& rhs) noexcept;

#if ELEMENTS_USE_THORVG
      // ThorVG canvas over buffer(), created on first use
      tvg::SwCanvas*    canvas() const;
#endif
      uint32_t*         buffer() const { return const_cast<uint32_t*>(_buffer.data()); }
      int               width() const  { return _width; }
      int               height() const { return _height; }

      void              flush();

   private:
                        pixmap_context(pixmap_context const&) = delete;
      pixmap_context&   operator=(pixmap_context const&) = delete;

      pixmap*              _target = nullptr;
      std::vector<uint32_t> _buffer;
#if ELEMENTS_USE_THORVG
      mutable tvg::SwCanvas* _canvas = nullptr;
#endif
      int                  _width = 0;
      int                  _height = 0;
   };

   ////////////////////////////////////////////////////////////////////////////
   // Inlines
   ////////////////////////////////////////////////////////////////////////////
   inline pixmap::pixmap(pixmap&& rhs)
    :
#if ELEMENTS_USE_THORVG
      _picture(rhs._picture),
#endif
      _own(std::move(rhs._own))
    , _raw(std::move(rhs._raw))
    , _px(rhs._px)
    , _width(rhs._width)
    , _height(rhs._height)
    , _scale(rhs._scale)
   {
#if ELEMENTS_USE_THORVG
      rhs._picture = nullptr;
#endif
      rhs._px = nullptr;
      rhs._width = 0;
      rhs._height = 0;
   }

   inline pixmap& pixmap::operator=(pixmap&& rhs)
   {
      if (this != &rhs)
      {
         release_picture();
#if ELEMENTS_USE_THORVG
         _picture = rhs._picture;
#endif
         _own = std::move(rhs._own);
         _raw = std::move(rhs._raw);
         _px = rhs._px;
         _width = rhs._width;
         _height = rhs._height;
         _scale = rhs._scale;
#if ELEMENTS_USE_THORVG
         rhs._picture = nullptr;
#endif
         rhs._px = nullptr;
         rhs._width = 0;
         rhs._height = 0;
      }
      return *this;
   }
}}

#endif
