/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
// ThorVG 無しのビルド (ELEMENTS_USE_THORVG=0) の字形の配置とフォントの差し込み口。
// 既定の実装は持たない (ThorVG 版・FreeType 版のどちらも ThorVG の部品に頼るため)。
// ホストが set_glyph_layout_backend / set_font_backend で差し込むまでは、何も
// 配置しない・何も登録しない «空» の実装を返す (落ちないように)。
#include <elements/support/glyph_utils.hpp>

namespace cycfi { namespace elements
{
   namespace
   {
      class null_glyph_layout_backend : public glyph_layout_backend
      {
      public:
         void layout(char const*, char const*, font const&, float size, float,
                     std::vector<char_pos>& positions, metrics& out) override
         {
            positions.clear();
            out = {size * 0.8f, size * 0.2f, 0.0f};
         }
      };

      class null_font_backend : public font_backend
      {
      public:
         void initialize() override {}
         void register_font(std::string const&) override {}
      };

      std::shared_ptr<glyph_layout_backend>& glyph_backend_instance()
      {
         static std::shared_ptr<glyph_layout_backend> s;
         return s;
      }

      std::shared_ptr<font_backend>& font_backend_instance()
      {
         static std::shared_ptr<font_backend> s;
         return s;
      }
   }

   void set_glyph_layout_backend(std::shared_ptr<glyph_layout_backend> b)
   {
      glyph_backend_instance() = std::move(b);
   }

   std::shared_ptr<glyph_layout_backend> get_glyph_layout_backend()
   {
      auto& b = glyph_backend_instance();
      if (!b)
         b = std::make_shared<null_glyph_layout_backend>();
      return b;
   }

   void set_font_backend(std::shared_ptr<font_backend> b)
   {
      font_backend_instance() = std::move(b);
   }

   std::shared_ptr<font_backend> get_font_backend()
   {
      auto& b = font_backend_instance();
      if (!b)
         b = std::make_shared<null_font_backend>();
      return b;
   }
}}
