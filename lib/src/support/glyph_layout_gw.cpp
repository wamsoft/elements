/*=============================================================================
   Copyright (c) 2016-2023 Joel de Guzman

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]

   Host-bridge (thorvg_gw_bridge) glyph layout backend.

   Counterpart of glyph_layout_ft.cpp for TVG_LOADER_GW builds: shaping and
   font metrics come from the host font engine through ThorVG's gw bridge
   (thorvg_gw_bridge.h) instead of linking FreeType+HarfBuzz directly. This
   unifies the measurement path with the text rendering path (both consume
   the same injected engine). The bridge must be registered by the host
   before any font registration / layout happens.
=============================================================================*/
#include <elements/support/glyph_utils.hpp>
#include <elements/support/text_utils.hpp>

#include <thorvg_gw_bridge.h>

#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace cycfi { namespace elements
{
   namespace
   {
      ////////////////////////////////////////////////////////////////////
      // Bridge face registry (keyed by file path or memory key)
      ////////////////////////////////////////////////////////////////////
      struct gw_face
      {
         void*          handle = nullptr;
         std::uint16_t  upem = 1000;
         float          ascent = 0;     // font units, positive
         float          descent = 0;    // font units, positive
         float          height = 0;     // font units
         bool           variable = false;   // fvar あり (bridge->isVariable)
         std::string    family;             // 埋め込みのファミリ名 (bridge->faceFamily)
      };

      struct gw_state
      {
         std::map<std::string, gw_face> faces;
         std::mutex mutex;

         ~gw_state()
         {
            if (auto* b = tvgGwGetBridge())
            {
               for (auto& [key, face] : faces)
                  if (face.handle)
                     b->closeFace(b->ctx, face.handle);
            }
         }
      };

      gw_state& get_gw()
      {
         static gw_state s;
         return s;
      }

      // Cache an opened bridge face handle under `key` (fills the metric
      // snapshot). Returns false when `handle` is null.
      bool cache_face(std::string const& key, void* handle)
      {
         auto* b = tvgGwGetBridge();
         if (!b || !handle)
            return false;
         gw_face face;
         face.handle = handle;
         face.upem = b->unitsPerEm(b->ctx, handle);
         if (face.upem == 0) face.upem = 1000;
         face.ascent = std::abs(float(b->ascender(b->ctx, handle)));
         face.descent = std::abs(float(b->descender(b->ctx, handle)));
         face.height = float(b->height(b->ctx, handle));
         // isVariable は後付けメンバ: 旧ホストでは NULL (= 不明 → 非可変扱い)
         face.variable = b->isVariable && b->isVariable(b->ctx, handle) != 0;
         if (b->faceFamily)
            if (char const* fam = b->faceFamily(b->ctx, handle))
               face.family = fam;
         auto& gw = get_gw();
         gw.faces[key] = face;
         return true;
      }

      // Open a bridge face over font bytes and cache it under `key`.
      // The bridge copies the bytes (copy=1), so the caller may free them.
      bool open_face(std::string const& key, std::uint8_t const* data,
                     std::size_t size)
      {
         auto* b = tvgGwGetBridge();
         if (!b || !data || size == 0 || key.empty())
            return false;

         auto& gw = get_gw();
         std::lock_guard<std::mutex> lock(gw.mutex);
         if (gw.faces.find(key) != gw.faces.end())
            return true;   // already registered

         return cache_face(key,
            b->openFace(b->ctx, reinterpret_cast<char const*>(data),
                        std::uint32_t(size), 1 /*copy*/));
      }

      // Open a bridge face by HOST KEY (shared bytes on the host side; no
      // copy). Used by register_font(path) where "path" is a host key.
      bool open_face_by_key(std::string const& key)
      {
         auto* b = tvgGwGetBridge();
         if (!b || !b->openFaceByKey || key.empty())
            return false;

         auto& gw = get_gw();
         std::lock_guard<std::mutex> lock(gw.mutex);
         if (gw.faces.find(key) != gw.faces.end())
            return true;   // already registered

         return cache_face(key, b->openFaceByKey(b->ctx, key.c_str()));
      }

      gw_face const* find_face(std::string const& key)
      {
         auto& gw = get_gw();
         std::lock_guard<std::mutex> lock(gw.mutex);
         auto it = gw.faces.find(key);
         return (it != gw.faces.end()) ? &it->second : nullptr;
      }

      ////////////////////////////////////////////////////////////////////
      // UTF-8 byte count helper (mirror of glyph_layout_ft.cpp)
      ////////////////////////////////////////////////////////////////////
      std::vector<int> utf8_byte_counts(char const* first, char const* last)
      {
         std::vector<int> counts;
         unsigned state = 0;
         unsigned codepoint = 0;
         int byte_count = 0;

         for (auto p = first; p != last; ++p)
         {
            ++byte_count;
            if (!decode_utf8(state, codepoint, uint8_t(*p)))
            {
               counts.push_back(byte_count);
               byte_count = 0;
            }
         }
         return counts;
      }

      ////////////////////////////////////////////////////////////////////
      // Shaped glyph collector for the bridge emit callback
      ////////////////////////////////////////////////////////////////////
      struct shaped_run
      {
         std::vector<TvgGwShapedGlyph> glyphs;
      };

      void shape_emit(void* ctx, TvgGwShapedGlyph const* g)
      {
         static_cast<shaped_run*>(ctx)->glyphs.push_back(*g);
      }
   }

   ////////////////////////////////////////////////////////////////////
   // Host-bridge glyph layout backend
   ////////////////////////////////////////////////////////////////////
   class gw_glyph_layout_backend : public glyph_layout_backend
   {
   public:
      ~gw_glyph_layout_backend() override = default;

      void layout(
         char const* first, char const* last,
         font const& f, float size,
         float x_offset,
         std::vector<char_pos>& positions,
         metrics& out_metrics) override
      {
         auto* b = tvgGwGetBridge();
         gw_face const* face = nullptr;
         if (b && !f.file().empty())
            face = find_face(f.file());

         if (!face)
         {
            out_metrics = {0, 0, 0};
            return;
         }

         // Metrics scaled from font units to the requested pixel size
         // (always from the primary face, matching draw-side line metrics)
         float units_scale = size / float(face->upem);
         out_metrics.ascent = face->ascent * units_scale;
         out_metrics.descent = face->descent * units_scale;
         float line_height = face->height * units_scale;
         out_metrics.leading = line_height - (out_metrics.ascent + out_metrics.descent);
         if (out_metrics.leading < 0) out_metrics.leading = 0;

         if (first == last)
            return;

         // Fallback face list. The draw side (canvas fill_text) resolves the
         // whole families list with per-glyph fallback in the host engine,
         // but shapeRun shapes with ONE face. Shaping everything with the
         // primary face measured fallback characters (e.g. Japanese behind a
         // Latin primary) with the .notdef advance, so caret positions were
         // wrong. Assign codepoints without a glyph in the primary face to
         // the first fallback face that has one (families order), split into
         // per-face runs, and concatenate the shaped positions.
         std::vector<gw_face const*> faces;
         faces.push_back(face);
         for (auto const& fb : f.fallback_files())
         {
            gw_face const* ff = find_face(fb);
            if (!ff && open_face_by_key(fb))
               ff = find_face(fb);
            if (ff)
               faces.push_back(ff);
         }

         // Decode codepoints alongside byte counts
         std::vector<int> byte_counts;
         std::vector<std::uint32_t> codepoints;
         {
            unsigned state = 0;
            unsigned cp = 0;
            int bc = 0;
            for (auto p = first; p != last; ++p)
            {
               ++bc;
               if (!decode_utf8(state, cp, uint8_t(*p)))
               {
                  byte_counts.push_back(bc);
                  codepoints.push_back(cp);
                  bc = 0;
               }
            }
         }
         int num_chars = int(byte_counts.size());

         positions.resize(num_chars);
         for (int i = 0; i < num_chars; ++i)
         {
            positions[i].x = 0;
            positions[i].advance = 0;
            positions[i].num_bytes = byte_counts[i];
         }

         // Pick a face per codepoint. Stick with the current face while it
         // has the glyph (avoids splitting runs on characters present in
         // several faces, e.g. spaces and ASCII inside Japanese text).
         std::vector<int> face_of(num_chars, 0);
         if (faces.size() > 1 && b->glyphIndex)
         {
            int cur = 0;
            for (int i = 0; i < num_chars; ++i)
            {
               std::uint32_t cp = codepoints[i];
               int chosen = -1;
               if (b->glyphIndex(b->ctx, faces[cur]->handle, cp) != 0)
                  chosen = cur;
               else
               {
                  for (int fi = 0; fi < int(faces.size()); ++fi)
                  {
                     if (fi == cur)
                        continue;
                     if (b->glyphIndex(b->ctx, faces[fi]->handle, cp) != 0)
                     {
                        chosen = fi;
                        break;
                     }
                  }
               }
               if (chosen < 0)
                  chosen = 0;   // nowhere: primary face renders .notdef
               face_of[i] = cur = chosen;
            }
         }

         // Shape per same-face run and concatenate positions. Cluster
         // values are byte offsets relative to the run start (UTF-8).
         float cursor_x = x_offset;
         int run_begin = 0;
         int byte_base = 0;
         while (run_begin < num_chars)
         {
            int run_end = run_begin + 1;
            while (run_end < num_chars && face_of[run_end] == face_of[run_begin])
               ++run_end;

            gw_face const* rf = faces[face_of[run_begin]];
            float run_scale = size / float(rf->upem);

            int run_bytes = 0;
            for (int i = run_begin; i < run_end; ++i)
               run_bytes += byte_counts[i];
            char const* run_first = first + byte_base;

            shaped_run run;
            b->shapeRun(b->ctx, rf->handle, run_first, std::uint32_t(run_bytes),
                        nullptr, shape_emit, &run);

            // Byte offset (within run) -> codepoint index (global)
            std::vector<int> byte_to_cp(run_bytes, -1);
            {
               int off = 0;
               for (int ci = run_begin; ci < run_end; ++ci)
               {
                  if (off < run_bytes)
                     byte_to_cp[off] = ci;
                  off += byte_counts[ci];
               }
            }

            auto glyph_count = run.glyphs.size();
            for (std::size_t gi = 0; gi < glyph_count; ++gi)
            {
               float advance = run.glyphs[gi].xAdvance * run_scale;
               int cluster = int(run.glyphs[gi].cluster);

               int ci = -1;
               if (cluster >= 0 && cluster < run_bytes)
                  ci = byte_to_cp[cluster];

               if (ci >= 0 && ci < num_chars)
               {
                  // Determine span: how many codepoints share this cluster
                  int next_ci = run_end;
                  if (gi + 1 < glyph_count)
                  {
                     int next_cluster = int(run.glyphs[gi + 1].cluster);
                     if (next_cluster >= 0 && next_cluster < run_bytes)
                     {
                        int nci = byte_to_cp[next_cluster];
                        if (nci > ci)
                           next_ci = nci;
                     }
                  }

                  int span = next_ci - ci;
                  float per_char = advance / std::max(1, span);

                  for (int k = 0; k < span && (ci + k) < num_chars; ++k)
                  {
                     positions[ci + k].x = cursor_x + k * per_char;
                     positions[ci + k].advance = per_char;
                  }
               }

               cursor_x += advance;
            }

            byte_base += run_bytes;
            run_begin = run_end;
         }
      }
   };

   ////////////////////////////////////////////////////////////////////
   // Host-bridge font backend
   ////////////////////////////////////////////////////////////////////
   class gw_font_backend : public font_backend
   {
   public:
      ~gw_font_backend() override = default;

      void initialize() override
      {
         // Nothing to do: the host engine is initialized by the host, and
         // the bridge is registered before fonts are loaded.
      }

      void register_font(std::string const& file_path) override
      {
         // Prefer opening by host key (shared bytes through the bridge).
         if (open_face_by_key(file_path))
            return;
         // Fallback: read the file ourselves and register the bytes (hosts
         // without a key resolver / genuine file paths).
         std::ifstream in(file_path, std::ios::binary);
         if (!in) return;
         std::vector<std::uint8_t> bytes(
            (std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>());
         open_face(file_path, bytes.data(), bytes.size());
      }

      void register_font_buffer(std::string const& key,
                                std::uint8_t const* data,
                                std::size_t size) override
      {
         open_face(key, data, size);
      }

      bool is_variable(std::string const& key) override
      {
         auto const* f = find_face(key);
         return f && f->variable;
      }

      std::string family_name(std::string const& key) override
      {
         auto const* f = find_face(key);
         return f ? f->family : std::string();
      }
   };

   ////////////////////////////////////////////////////////////////////
   // Global backend state (mirror of glyph_layout_ft.cpp; only one of the
   // two files is compiled per build, selected by TVG_LOADER_GW)
   ////////////////////////////////////////////////////////////////////
   namespace
   {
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
         b = std::make_shared<gw_glyph_layout_backend>();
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
         b = std::make_shared<gw_font_backend>();
      return b;
   }
}}
