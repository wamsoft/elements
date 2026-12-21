/*=============================================================================
   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#include <elements/support/detail/soft_raster.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#  define ELEMENTS_SOFT_SSE2 1
#  include <emmintrin.h>
#elif (defined(__ARM_NEON) && defined(__aarch64__)) || defined(_M_ARM64)
#  define ELEMENTS_SOFT_NEON 1
#  include <arm_neon.h>
#endif
#include <cstdint>

namespace cycfi::elements::detail
{
   namespace
   {
      inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
      // 0 以上の値の floor / ceil (std::floor / ceil は SSE2 既定の x64 だと関数呼び出しになる)
      inline int floor_pos(float v) { return int(v); }
      inline int ceil_pos(float v) { const int i = int(v); return i + (float(i) < v); }
      inline float len2d(float dx, float dy) { return std::sqrt(dx * dx + dy * dy); }   // std::hypot は遅い
   }

   ////////////////////////////////////////////////////////////////////////////
   // 区間合成
   ////////////////////////////////////////////////////////////////////////////
   namespace
   {
      // 4 チャンネルを x*k/255 (四捨五入) する。2 チャンネルずつまとめて掛ける
      inline std::uint32_t mul_px(std::uint32_t d, std::uint32_t k)
      {
         std::uint32_t rb = (d & 0x00ff00ffu) * k + 0x00800080u;
         rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
         std::uint32_t ag = ((d >> 8) & 0x00ff00ffu) * k + 0x00800080u;
         ag = (ag + ((ag >> 8) & 0x00ff00ffu)) & 0xff00ff00u;
         return rb | ag;
      }

#if ELEMENTS_SOFT_SSE2
      inline __m128i mul255_epi16(__m128i x, __m128i k)
      {
         __m128i t = _mm_add_epi16(_mm_mullo_epi16(x, k), _mm_set1_epi16(128));
         return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
      }
#endif
#if ELEMENTS_SOFT_NEON
      inline uint8x8_t mul255_u8(uint8x8_t x, uint8x8_t k)
      {
         uint16x8_t t = vmull_u8(x, k);
         return vrshrn_n_u16(vaddq_u16(t, vrshrq_n_u16(t, 8)), 8);
      }
#endif
   }

   void blend_solid_span(std::uint32_t* dst, int n, std::uint32_t src)
   {
      const std::uint32_t sa = src >> 24;
      if (sa == 255)
      {
#if ELEMENTS_SOFT_SSE2
         const __m128i v = _mm_set1_epi32(int(src));
         int j = 0;
         for (; j + 8 <= n; j += 8)
         {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + j), v);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + j + 4), v);
         }
         for (; j < n; ++j) dst[j] = src;
#else
         std::fill_n(dst, n, src);
#endif
         return;
      }
      if (src == 0 || n <= 0) return;
      const std::uint32_t inv = 255 - sa;
      int i = 0;
#if ELEMENTS_SOFT_SSE2
      const __m128i z = _mm_setzero_si128();
      const __m128i k = _mm_set1_epi16(short(inv));
      const __m128i s = _mm_set1_epi32(int(src));
      for (; i + 8 <= n; i += 8)
      {
         // 8 画素ずつ (2 本を並べて依存を切る)
         __m128i d0 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(dst + i));
         __m128i d1 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(dst + i + 4));
         __m128i lo0 = mul255_epi16(_mm_unpacklo_epi8(d0, z), k);
         __m128i hi0 = mul255_epi16(_mm_unpackhi_epi8(d0, z), k);
         __m128i lo1 = mul255_epi16(_mm_unpacklo_epi8(d1, z), k);
         __m128i hi1 = mul255_epi16(_mm_unpackhi_epi8(d1, z), k);
         _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_add_epi8(_mm_packus_epi16(lo0, hi0), s));
         _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 4), _mm_add_epi8(_mm_packus_epi16(lo1, hi1), s));
      }
      for (; i + 4 <= n; i += 4)
      {
         __m128i d = _mm_loadu_si128(reinterpret_cast<__m128i const*>(dst + i));
         __m128i lo = mul255_epi16(_mm_unpacklo_epi8(d, z), k);
         __m128i hi = mul255_epi16(_mm_unpackhi_epi8(d, z), k);
         _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_add_epi8(_mm_packus_epi16(lo, hi), s));
      }
#elif ELEMENTS_SOFT_NEON
      const uint8x8_t k = vdup_n_u8(std::uint8_t(inv));
      const uint8x16_t s = vreinterpretq_u8_u32(vdupq_n_u32(src));
      for (; i + 4 <= n; i += 4)
      {
         uint8x16_t d = vreinterpretq_u8_u32(vld1q_u32(dst + i));
         uint8x16_t r = vcombine_u8(mul255_u8(vget_low_u8(d), k), mul255_u8(vget_high_u8(d), k));
         vst1q_u32(dst + i, vreinterpretq_u32_u8(vaddq_u8(r, s)));
      }
#endif
      for (; i < n; ++i)
         dst[i] = src + mul_px(dst[i], inv);
   }

   void blend_premul_span(std::uint32_t* dst, std::uint32_t const* src, int n, std::uint32_t ga)
   {
      int i = 0;
#if ELEMENTS_SOFT_SSE2
      const __m128i z = _mm_setzero_si128();
      const __m128i ff = _mm_set1_epi16(255);
      const __m128i g = _mm_set1_epi16(short(ga));
      for (; i + 4 <= n; i += 4)
      {
         __m128i s = _mm_loadu_si128(reinterpret_cast<__m128i const*>(src + i));
         if (_mm_movemask_epi8(_mm_cmpeq_epi32(s, z)) == 0xffff)
            continue;   // 4 画素とも透明 (文字の隙間に多い)
         __m128i slo = _mm_unpacklo_epi8(s, z), shi = _mm_unpackhi_epi8(s, z);
         if (ga != 255) { slo = mul255_epi16(slo, g); shi = mul255_epi16(shi, g); }
         // 各画素の α を 4 チャンネルへ広げて 255 - α
         __m128i klo = _mm_sub_epi16(ff, _mm_shufflehi_epi16(_mm_shufflelo_epi16(slo, 0xff), 0xff));
         __m128i khi = _mm_sub_epi16(ff, _mm_shufflehi_epi16(_mm_shufflelo_epi16(shi, 0xff), 0xff));
         __m128i d = _mm_loadu_si128(reinterpret_cast<__m128i const*>(dst + i));
         __m128i lo = _mm_add_epi16(slo, mul255_epi16(_mm_unpacklo_epi8(d, z), klo));
         __m128i hi = _mm_add_epi16(shi, mul255_epi16(_mm_unpackhi_epi8(d, z), khi));
         _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_packus_epi16(lo, hi));
      }
#elif ELEMENTS_SOFT_NEON
      const uint8x8_t g = vdup_n_u8(std::uint8_t(ga));
      const uint8x8_t amask_idx = vcreate_u8(0x0707070703030303ull);
      for (; i + 4 <= n; i += 4)
      {
         uint32x4_t s32 = vld1q_u32(src + i);
         if (vmaxvq_u32(s32) == 0)
            continue;
         uint8x16_t s = vreinterpretq_u8_u32(s32);
         uint8x8_t slo = vget_low_u8(s), shi = vget_high_u8(s);
         if (ga != 255) { slo = mul255_u8(slo, g); shi = mul255_u8(shi, g); }
         uint8x8_t klo = vmvn_u8(vtbl1_u8(slo, amask_idx));
         uint8x8_t khi = vmvn_u8(vtbl1_u8(shi, amask_idx));
         uint8x16_t d = vreinterpretq_u8_u32(vld1q_u32(dst + i));
         uint8x8_t lo = vadd_u8(slo, mul255_u8(vget_low_u8(d), klo));
         uint8x8_t hi = vadd_u8(shi, mul255_u8(vget_high_u8(d), khi));
         vst1q_u32(dst + i, vreinterpretq_u32_u8(vcombine_u8(lo, hi)));
      }
#endif
      for (; i < n; ++i)
      {
         std::uint32_t s = src[i];
         if (!s) continue;
         if (ga != 255) s = mul_px(s, ga);
         dst[i] = s + mul_px(dst[i], 255 - (s >> 24));
      }
   }

   void clear_rect(soft_target const& t, soft_rect const& r)
   {
      const int x0 = std::max(r.x0, 0), x1 = std::min(r.x1, t.width);
      const int y0 = std::max(r.y0, 0), y1 = std::min(r.y1, t.height);
      if (x0 >= x1 || y0 >= y1) return;
      if (x0 == 0 && x1 == t.width && t.stride == t.width)
      {
         std::fill_n(t.pixels + std::size_t(y0) * t.stride, std::size_t(y1 - y0) * t.stride, 0u);
         return;
      }
      for (int y = y0; y < y1; ++y)
         std::fill_n(t.pixels + std::size_t(y) * t.stride + x0, x1 - x0, 0u);
   }

   namespace
   {
      // blend_cov をゼロの上に重ねた結果 (= 書くだけ)。丸めは blend_cov と同じ
      inline void store_cov(std::uint32_t* dst, int n, std::uint32_t cov, std::uint32_t pa,
                            std::uint32_t pr, std::uint32_t pg, std::uint32_t pb)
      {
         if (n <= 0) return;
         std::uint32_t v = 0;
         if (cov >= 256)
            v = (pa << 24) | (pr << 16) | (pg << 8) | pb;
         else if (cov)
         {
            const std::uint32_t sa = (pa * cov) >> 8;
            if (sa)
               v = (sa << 24) | (((pr * cov) >> 8) << 16) | (((pg * cov) >> 8) << 8) | ((pb * cov) >> 8);
         }
         std::fill_n(dst, n, v);
      }

      // 単色 (前乗算の pa/pr/pg/pb) を被覆率 cov (0..256) で n 画素に重ねる
      inline void blend_cov(std::uint32_t* dst, int n, std::uint32_t cov, std::uint32_t pa,
                            std::uint32_t pr, std::uint32_t pg, std::uint32_t pb)
      {
         if (n <= 0 || !cov) return;
         if (cov >= 256)
         {
            blend_solid_span(dst, n, (pa << 24) | (pr << 16) | (pg << 8) | pb);
            return;
         }
         const std::uint32_t sa = (pa * cov) >> 8;
         if (sa)
            blend_solid_span(dst, n, (sa << 24) | (((pr * cov) >> 8) << 16) | (((pg * cov) >> 8) << 8) | ((pb * cov) >> 8));
      }
   }

   ////////////////////////////////////////////////////////////////////////////
   // 軸に沿った矩形 (UI で一番多い図形)。辺の被覆率を式で出して直接塗る
   ////////////////////////////////////////////////////////////////////////////
   bool soft_raster::fill_axis_rect(soft_target const& t, std::uint8_t r, std::uint8_t g,
                                    std::uint8_t b, std::uint8_t a)
   {
      if (_subs.size() != 1) return false;
      auto p = _subs[0].p;
      if (p.size() == 5 && p[4].x == p[0].x && p[4].y == p[0].y) p.pop_back();
      if (p.size() != 4) return false;
      for (int i = 0; i < 4; ++i)
      {
         pt const& u = p[i];
         pt const& v = p[(i + 1) & 3];
         if (u.x != v.x && u.y != v.y) return false;   // 斜めの辺がある
      }
      const float x0 = std::min({p[0].x, p[1].x, p[2].x, p[3].x});
      const float x1 = std::max({p[0].x, p[1].x, p[2].x, p[3].x});
      const float y0 = std::min({p[0].y, p[1].y, p[2].y, p[3].y});
      const float y1 = std::max({p[0].y, p[1].y, p[2].y, p[3].y});
      // 4 点がどれも矩形の角にあること
      for (auto const& q : p)
         if ((q.x != x0 && q.x != x1) || (q.y != y0 && q.y != y1)) return false;
      soft_rect z = t.zero;   // 遅らせたクリアの範囲 (描画先の中に詰める)
      z.x0 = std::max(z.x0, 0); z.y0 = std::max(z.y0, 0);
      z.x1 = std::min(z.x1, t.width); z.y1 = std::min(z.y1, t.height);
      const bool has_zero = !z.empty();
      if (x1 <= x0 || y1 <= y0 || a == 0)
      {
         if (has_zero) clear_rect(t, z);
         return true;
      }

      const int cx0 = std::max(t.clip.x0, 0), cx1 = std::min(t.clip.x1, t.width);
      const int cy0 = std::max(t.clip.y0, 0), cy1 = std::min(t.clip.y1, t.height);
      const int py0 = std::max(int(std::floor(y0)), cy0), py1 = std::min(int(std::ceil(y1)), cy1);
      const int qx0 = int(std::floor(x0)), qx1 = int(std::floor(x1));   // 左右の端の列
      if (py0 >= py1 || std::max(qx0, cx0) >= std::min(int(std::ceil(x1)), cx1))
      {
         if (has_zero) clear_rect(t, z);
         return true;
      }

      const std::uint32_t pa = a, pr = (r * a + 127) / 255, pg = (g * a + 127) / 255, pb = (b * a + 127) / 255;
      auto to256 = [](float c) { return c >= 1.0f ? 256u : c <= 0.0f ? 0u : std::uint32_t(c * 256.0f + 0.5f); };
      // 列の被覆率: 左端の列 / 中 (1) / 右端の列
      const float cl = (qx0 == qx1) ? (x1 - x0) : (float(qx0 + 1) - x0);
      const float cr = (qx0 == qx1) ? 0.0f : (x1 - float(qx1));
      // 遅らせたクリアの範囲 z の中は «ゼロの上に重ねる» = 書くだけ。矩形が塗らない
      // 部分 (z の中で矩形の外・クリップの外) はゼロを書く。z の外は普通に重ねる
      const int wx0 = std::max(qx0, cx0);
      const int wx1 = std::min((qx1 != qx0 && cr > 0.0f) ? qx1 + 1 : std::max(qx1, qx0 + 1), cx1);
      auto put = [&](std::uint32_t* row, bool row_z, int xa, int xb, std::uint32_t cov) {
         if (xa >= xb) return;
         if (!row_z) { blend_cov(row + xa, xb - xa, cov, pa, pr, pg, pb); return; }
         const int za = std::clamp(z.x0, xa, xb), zb = std::clamp(z.x1, xa, xb);
         blend_cov(row + xa, za - xa, cov, pa, pr, pg, pb);
         store_cov(row + za, zb - za, cov, pa, pr, pg, pb);
         blend_cov(row + zb, xb - zb, cov, pa, pr, pg, pb);
      };
      const int ry0 = has_zero ? std::min(py0, z.y0) : py0;
      const int ry1 = has_zero ? std::max(py1, z.y1) : py1;
      for (int y = ry0; y < ry1; ++y)
      {
         std::uint32_t* row = t.pixels + std::size_t(y) * t.stride;
         const bool row_z = has_zero && y >= z.y0 && y < z.y1;
         if (y < py0 || y >= py1)
         {
            if (row_z) std::fill_n(row + z.x0, z.x1 - z.x0, 0u);
            continue;
         }
         if (row_z)
         {
            if (z.x0 < wx0) std::fill_n(row + z.x0, std::min(wx0, z.x1) - z.x0, 0u);
            if (wx1 < z.x1) { const int a0 = std::max(wx1, z.x0); std::fill_n(row + a0, z.x1 - a0, 0u); }
         }
         const float cy = std::min(float(y + 1), y1) - std::max(float(y), y0);
         if (qx0 >= cx0 && qx0 < cx1)
            put(row, row_z, qx0, qx0 + 1, to256(cl * cy));
         const int s0 = std::max(qx0 + 1, cx0), s1 = std::min(qx1, cx1);
         put(row, row_z, s0, s1, to256(cy));
         if (qx1 != qx0 && qx1 >= cx0 && qx1 < cx1 && cr > 0.0f)
            put(row, row_z, qx1, qx1 + 1, to256(cr * cy));
      }
      return true;
   }

   ////////////////////////////////////////////////////////////////////////////
   // path → 折れ線 (device 座標)
   ////////////////////////////////////////////////////////////////////////////
   void soft_raster::flatten(vg::path_command const* cmds, std::size_t ncmds,
                             vg::point const* pts, std::size_t npts, vg::matrix const& m)
   {
      _subs.clear();
      auto xf = [&m](vg::point const& p) -> pt {
         return { m.e11 * p.x + m.e12 * p.y + m.e13, m.e21 * p.x + m.e22 * p.y + m.e23 };
      };
      std::size_t pi = 0;
      pt cur{0, 0};
      for (std::size_t i = 0; i < ncmds; ++i)
      {
         switch (cmds[i])
         {
            case vg::path_command::MoveTo:
               if (pi >= npts) return;
               cur = xf(pts[pi++]);
               _subs.push_back({});
               _subs.back().p.push_back(cur);
               break;
            case vg::path_command::LineTo:
               if (pi >= npts) return;
               if (_subs.empty()) { _subs.push_back({}); _subs.back().p.push_back(cur); }
               cur = xf(pts[pi++]);
               _subs.back().p.push_back(cur);
               break;
            case vg::path_command::CubicTo:
            {
               if (pi + 3 > npts) return;
               if (_subs.empty()) { _subs.push_back({}); _subs.back().p.push_back(cur); }
               pt p0 = cur, p1 = xf(pts[pi]), p2 = xf(pts[pi + 1]), p3 = xf(pts[pi + 2]);
               pi += 3;
               // 分割数は制御点の折れ線の長さから (おおよそ 2px ごと)
               float len = len2d(p1.x - p0.x, p1.y - p0.y) + len2d(p2.x - p1.x, p2.y - p1.y)
                         + len2d(p3.x - p2.x, p3.y - p2.y);
               int n = std::clamp(int(std::ceil(len / 2.0f)), 2, 64);
               for (int k = 1; k <= n; ++k)
               {
                  float t = float(k) / n, u = 1 - t;
                  float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
                  _subs.back().p.push_back({ a * p0.x + b * p1.x + c * p2.x + d * p3.x,
                                             a * p0.y + b * p1.y + c * p2.y + d * p3.y });
               }
               cur = p3;
               break;
            }
            case vg::path_command::Close:
               if (!_subs.empty())
               {
                  _subs.back().closed = true;
                  cur = _subs.back().p.front();
               }
               break;
         }
      }
   }

   ////////////////////////////////////////////////////////////////////////////
   // 多角形を辺として登録 (force_ccw: 向きを揃える = 重なりを和集合にする)
   ////////////////////////////////////////////////////////////////////////////
   void soft_raster::add_polygon(std::vector<pt> const& poly, bool force_ccw)
   {
      std::size_t n = poly.size();
      if (n < 3) return;
      bool reverse = false;
      if (force_ccw)
      {
         float area = 0;
         for (std::size_t i = 0; i < n; ++i)
         {
            auto const& a = poly[i];
            auto const& b = poly[(i + 1) % n];
            area += a.x * b.y - b.x * a.y;
         }
         reverse = area < 0;
      }
      for (std::size_t i = 0; i < n; ++i)
      {
         pt a = poly[i], b = poly[(i + 1) % n];
         if (reverse) std::swap(a, b);
         _edges.push_back(a);
         _edges.push_back(b);
         _bx0 = std::min({_bx0, a.x, b.x}); _bx1 = std::max({_bx1, a.x, b.x});
         _by0 = std::min({_by0, a.y, b.y}); _by1 = std::max({_by1, a.y, b.y});
      }
   }

   ////////////////////////////////////////////////////////////////////////////
   // 1 本の辺の符号付き面積を積算 (行ごとに横へ足し込むと被覆率になる方式)
   ////////////////////////////////////////////////////////////////////////////
   void soft_raster::accumulate_line(pt p0, pt p1)
   {
      // 積算領域の左右の端 (x = 0, _rw) で辺を切り分ける。はみ出した部分は端の縦線に
      // 置き換わる (左へはみ出した分は積算で内側に効き、右へはみ出した分は見えない列に
      // 落ちる)。端点の x を詰めるだけだと、領域をまたぐ辺の傾きが変わってしまう
      p0.x -= _rx; p1.x -= _rx;
      float ts[4];
      int n = 0;
      ts[n++] = 0.0f;
      const float dx = p1.x - p0.x;
      if (dx != 0.0f)
      {
         for (float bound : {0.0f, float(_rw)})
         {
            const float tv = (bound - p0.x) / dx;
            if (tv > 0.0f && tv < 1.0f) ts[n++] = tv;
         }
         if (n == 3 && ts[1] > ts[2]) std::swap(ts[1], ts[2]);
      }
      ts[n++] = 1.0f;
      if (n == 2)
      {
         accumulate_local(p0, p1);
         return;
      }
      const float dy = p1.y - p0.y;
      pt a = p0;
      for (int i = 1; i < n; ++i)
      {
         const pt b = i + 1 == n ? p1 : pt{p0.x + dx * ts[i], p0.y + dy * ts[i]};
         accumulate_local(a, b);
         a = b;
      }
   }

   void soft_raster::accumulate_local(pt p0, pt p1)
   {
      const int W = _rw + 2;
      // 呼ぶ側で領域の左右の端で切り分けてあるので、外側の部分は端の縦線に詰める
      p0.x = clampf(p0.x, 0.0f, float(_rw));
      p1.x = clampf(p1.x, 0.0f, float(_rw));
      p0.y -= _ry; p1.y -= _ry;
      if (p0.y == p1.y) return;
      float dir = 1.0f;
      if (p0.y > p1.y) { std::swap(p0, p1); dir = -1.0f; }
      const float dxdy = (p1.x - p0.x) / (p1.y - p0.y);
      float x = p0.x;
      float y0 = p0.y;
      if (y0 < 0) { x = clampf(x - y0 * dxdy, 0.0f, float(_rw)); y0 = 0; }
      const float y1 = std::min(p1.y, float(_rh));
      if (y0 >= y1) return;
      const int ylast = ceil_pos(y1);
      for (int y = int(y0); y < ylast; ++y)
      {
         float* row = _acc.data() + std::size_t(y) * W;
         int& rmin = _rmin[y];
         int& rmax = _rmax[y];
         const float dy = std::min(float(y + 1), y1) - std::max(float(y), y0);
         // 端点は [0, _rw] に詰めてあるが、たどる途中の誤差でわずかにはみ出すことがある
         // (-1 列目や _rw + 2 列目に書くと、積算と印の配列の外になる)
         const float xnext = clampf(x + dxdy * dy, 0.0f, float(_rw));
         const float d = dy * dir;
         const float x0 = std::min(x, xnext), x1 = std::max(x, xnext);
         const int x0i = floor_pos(x0);   // x は [0, _rw] に詰めてある
         const float x0floor = float(x0i);
         const int x1i = ceil_pos(x1);
         const float x1ceil = float(x1i);
         if (x0i < rmin) rmin = x0i;
         const int xlast = std::max(x1i, x0i + 1);
         if (xlast > rmax) rmax = xlast;
         {
            // 積算を書いた列 [x0i, xlast] を印す (合成で 0 の列を読み飛ばすため)
            std::uint64_t* mrow = _mask.data() + std::size_t(y) * _mw;
            for (int xi = x0i; xi <= xlast; ++xi)
               mrow[xi >> 6] |= std::uint64_t(1) << (xi & 63);
         }
         if (x1i <= x0i + 1)
         {
            const float xmf = 0.5f * (x + xnext) - x0floor;
            row[x0i] += d - d * xmf;
            row[x0i + 1] += d * xmf;
         }
         else
         {
            const float s = 1.0f / (x1 - x0);
            const float x0f = x0 - x0floor;
            const float a0 = 0.5f * s * (1.0f - x0f) * (1.0f - x0f);
            const float x1f = x1 - x1ceil + 1.0f;
            const float am = 0.5f * s * x1f * x1f;
            row[x0i] += d * a0;
            if (x1i == x0i + 2)
               row[x0i + 1] += d * (1.0f - a0 - am);
            else
            {
               const float a1 = s * (1.5f - x0f);
               row[x0i + 1] += d * (a1 - a0);
               for (int xi = x0i + 2; xi < x1i - 1; ++xi)
                  row[xi] += d * s;
               const float a2 = a1 + float(x1i - x0i - 3) * s;
               row[x1i - 1] += d * (1.0f - a2 - am);
            }
            row[x1i] += d * am;
         }
         x = xnext;
      }
   }

   ////////////////////////////////////////////////////////////////////////////
   // 登録した辺を塗って合成
   ////////////////////////////////////////////////////////////////////////////
   void soft_raster::render(soft_target const& t, std::uint8_t r, std::uint8_t g,
                            std::uint8_t b, std::uint8_t a)
   {
      if (_edges.empty() || (a == 0 && !_grad)) return;
      soft_rect rc = t.clip;
      rc.x0 = std::max(rc.x0, int(std::floor(_bx0)));
      rc.y0 = std::max(rc.y0, int(std::floor(_by0)));
      rc.x1 = std::min(rc.x1, int(std::ceil(_bx1)) + 1);
      rc.y1 = std::min(rc.y1, int(std::ceil(_by1)) + 1);
      rc.x0 = std::max(rc.x0, 0); rc.y0 = std::max(rc.y0, 0);
      rc.x1 = std::min(rc.x1, t.width); rc.y1 = std::min(rc.y1, t.height);
      if (rc.empty()) return;

      // 縦 band 行ずつ処理する。積算バッファを band 分 (幅 x band 行) に抑えると、
      // 合成のたびに触る積算の行がキャッシュに残る (図形全体の高さで取ると、各行の
      // 積算は 1 行ぶん離れた別のキャッシュ行になり、フレームの間に追い出されて
      // 行ごとにミスする。大きな面で ThorVG より遅かった主因)
      constexpr int band = 32;
      _rx = rc.x0; _rw = rc.x1 - rc.x0;
      const int W = _rw + 2;
      // 積算バッファは「使ったら 0 に戻す」約束で使い回す (毎回の全面クリアをしない)
      if (_acc.size() < std::size_t(W) * band)
         _acc.assign(std::size_t(W) * band, 0.0f);
      _mw = (W + 63) >> 6;
      if (_mask.size() < std::size_t(_mw) * band)
         _mask.assign(std::size_t(_mw) * band, 0);   // これも使ったら 0 に戻す約束で使い回す

      // 前乗算の色 (被覆率 1 のとき)
      const std::uint32_t pa = a, pr = (r * a + 127) / 255, pg = (g * a + 127) / 255, pb = (b * a + 127) / 255;
      const std::uint32_t solid = (pa << 24) | (pr << 16) | (pg << 8) | pb;
      soft_gradient const* grad = _grad;
      int grad_y = 0;   // いま合成している行 (device)
      auto blend = [&](std::uint32_t* dst, int n, std::uint32_t cov /*0..256*/) {
         if (grad)
         {
            const int x0 = int(dst - (t.pixels + std::size_t(grad_y) * t.stride));
            const float base = grad->gy * (float(grad_y) + 0.5f) + grad->g0;
            auto lut_at = [&](float tv) {
               const int i = tv <= 0.0f ? 0 : tv >= 1.0f ? 255 : int(tv * 255.0f + 0.5f);
               return grad->lut[i];
            };
            auto scale = [cov](std::uint32_t c) {
               if (cov >= 256) return c;
               return (((c >> 24) * cov >> 8) << 24) | ((((c >> 16) & 0xff) * cov >> 8) << 16)
                    | ((((c >> 8) & 0xff) * cov >> 8) << 8) | ((c & 0xff) * cov >> 8);
            };
            if (grad->radial)
            {
               const float py = float(grad_y) + 0.5f;
               for (int i = 0; i < n; ++i)
               {
                  const float px = float(x0 + i) + 0.5f;
                  const float ux = grad->i11 * px + grad->i12 * py + grad->i13;
                  const float uy = grad->i21 * px + grad->i22 * py + grad->i23;
                  const std::uint32_t c = scale(lut_at(grad->radial_t(ux, uy)));
                  blend_solid_span(dst + i, 1, c);
               }
               return;
            }
            if (grad->gx == 0.0f)
            {
               blend_solid_span(dst, n, scale(lut_at(base)));   // 縦のグラデーション: 行で 1 色
               return;
            }
            for (int i = 0; i < n; ++i)
            {
               const std::uint32_t c = scale(lut_at(grad->gx * (float(x0 + i) + 0.5f) + base));
               blend_solid_span(dst + i, 1, c);
            }
            return;
         }
         if (cov >= 256) { blend_solid_span(dst, n, solid); return; }
         const std::uint32_t sa = (pa * cov) >> 8, sr = (pr * cov) >> 8, sg = (pg * cov) >> 8, sb = (pb * cov) >> 8;
         if (sa) blend_solid_span(dst, n, (sa << 24) | (sr << 16) | (sg << 8) | sb);
      };
      auto to_cov = [eo = _even_odd](float sum) -> std::uint32_t {
         float c = std::fabs(sum);
         if (eo)
         {
            // 偶奇: 重なりの回数の偶奇で折り返す (2 回 = 0、1 回 = 1、縁は端数のまま)
            c = std::fmod(c, 2.0f);
            if (c > 1.0f) c = 2.0f - c;
         }
         return c >= 1.0f ? 256u : std::uint32_t(c * 256.0f + 0.5f);
      };

      for (int by = rc.y0; by < rc.y1; by += band)
      {
         _ry = by;
         _rh = std::min(band, rc.y1 - by);
         _rmin.assign(_rh, INT32_MAX);
         _rmax.assign(_rh, -1);
         {
            const float yb0 = float(_ry), yb1 = float(_ry + _rh);
            for (std::size_t i = 0; i + 1 < _edges.size(); i += 2)
            {
               pt const& e0 = _edges[i];
               pt const& e1 = _edges[i + 1];
               if (std::max(e0.y, e1.y) <= yb0 || std::min(e0.y, e1.y) >= yb1)
                  continue;   // この band に掛からない辺
               accumulate_line(e0, e1);
            }
         }
         for (int y = 0; y < _rh; ++y)
         {
            if (_rmax[y] < 0) continue;
            float* row = _acc.data() + std::size_t(y) * W;
            std::uint32_t* dst = t.pixels + std::size_t(_ry + y) * t.stride + _rx;
            grad_y = _ry + y;
            std::uint64_t* mrow = _mask.data() + std::size_t(y) * _mw;
            // 印のある列だけ順に足していき、次の印までは被覆率が同じなのでまとめて塗る
            float sum = 0;
            int prev = 0;
            std::uint32_t cov = 0;
            const int w0 = std::max(_rmin[y], 0) >> 6, w1 = std::min(_rmax[y], W - 1) >> 6;
            for (int wi = w0; wi <= w1; ++wi)
            {
               std::uint64_t bits = mrow[wi];
               mrow[wi] = 0;
               while (bits)
               {
                  const int x = (wi << 6) + std::countr_zero(bits);
                  bits &= bits - 1;
                  sum += row[x];
                  row[x] = 0.0f;
                  const std::uint32_t ncov = to_cov(sum);
                  if (ncov == cov)
                     continue;   // 被覆率が変わらない列はつなげて 1 区間で塗る (水平に近い辺の行)
                  const int xe = std::min(x, _rw);
                  if (cov && prev < xe)
                     blend(dst + prev, xe - prev, cov);
                  cov = ncov;
                  prev = xe;
               }
            }
            // 最後の印の右側 (閉じた図形なら sum は 0)
            if (cov && prev < _rw)
               blend(dst + prev, _rw - prev, cov);
         }
      }
   }

   void soft_raster::fill(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                          vg::point const* pts, std::size_t npts, vg::matrix const& m,
                          std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a,
                          bool even_odd)
   {
      flatten(cmds, ncmds, pts, npts, m);
      _even_odd = even_odd;
      struct reset { bool& f; ~reset() { f = false; } } reset_eo{_even_odd};
      if (!_grad && fill_axis_rect(t, r, g, b, a))
         return;
      if (!t.zero.empty())
         clear_rect(t, t.zero);   // 軸に沿った矩形でなければ先にクリアを済ませる
      _edges.clear();
      _bx0 = _by0 = 1e30f; _bx1 = _by1 = -1e30f;
      for (auto const& s : _subs)
         add_polygon(s.p, false);   // 塗りは閉じていなくても閉じて扱う
      render(t, r, g, b, a);
   }

   float soft_gradient::radial_t(float ux, float uy) const
   {
      // 円 C(t) = F + t (C - F)、半径 R(t) = fr + t (r - fr) が点 p を通る t のうち、
      // R(t) >= 0 で大きい方 (外側の円が手前に描かれる規則)
      const float cdx = cx - fx, cdy = cy - fy, dr = r - fr;
      const float px = ux - fx, py = uy - fy;
      const float a = cdx * cdx + cdy * cdy - dr * dr;
      const float b = px * cdx + py * cdy + fr * dr;
      const float c = px * px + py * py - fr * fr;
      if (std::fabs(a) < 1e-6f * (r * r + 1e-6f))
      {
         if (std::fabs(b) < 1e-12f) return 0.0f;
         const float tv = c / (2.0f * b);
         return fr + tv * dr >= 0.0f ? tv : 0.0f;
      }
      const float disc = b * b - a * c;
      if (disc < 0.0f) return 0.0f;
      const float sq = std::sqrt(disc);
      const float t1 = (b + sq) / a, t2 = (b - sq) / a;
      const float hi = std::max(t1, t2), lo = std::min(t1, t2);
      if (fr + hi * dr >= 0.0f) return hi;
      if (fr + lo * dr >= 0.0f) return lo;
      return 0.0f;
   }

   void soft_raster::fill(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                          vg::point const* pts, std::size_t npts, vg::matrix const& m,
                          soft_gradient const& grad, bool even_odd)
   {
      _grad = &grad;
      fill(t, cmds, ncmds, pts, npts, m, 0, 0, 0, 255, even_odd);
      _grad = nullptr;
   }

   ////////////////////////////////////////////////////////////////////////////
   // 線: 左右の縁を 1 本ずつの輪郭にして塗る (辺の数が少なくて速い)。
   // 外側の角は面取り (ThorVG の既定と同じ)、内側の角は縁どうしの交点で結ぶ。
   // 交点が前後の線分からはみ出す (線分が太さに比べて短い・折り返しが急) ときは
   // false を返し、線分ごとの四角形の和集合 (stroke_quads) で描く
   ////////////////////////////////////////////////////////////////////////////
   bool soft_raster::stroke_contour(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw)
   {
      const std::size_t n = p.size();
      const std::size_t nseg = nrm.size();
      const float hw2 = hw * hw;
      _cl.clear();
      _cr.clear();
      auto seg_len = [&](std::size_t i) {
         pt const& a = p[i];
         pt const& b = p[(i + 1) % n];
         return len2d(b.x - a.x, b.y - a.y);
      };
      // 頂点 i の角 (入る線分 i0、出る線分 i1)
      auto join = [&](std::size_t i, std::size_t i0, std::size_t i1) -> bool {
         pt const& v = p[i];
         pt const& n0 = nrm[i0];
         pt const& n1 = nrm[i1];
         const float c = (n0.x * n1.x + n0.y * n1.y) / hw2;   // 曲がる角度の cos
         if (c >= 0.99995f)
         {
            // ほぼまっすぐ: 両側とも 1 点
            const float k = 1.0f / (1.0f + c);
            const pt m{(n0.x + n1.x) * k, (n0.y + n1.y) * k};
            _cl.push_back({v.x + m.x, v.y + m.y});
            _cr.push_back({v.x - m.x, v.y - m.y});
            return true;
         }
         if (c <= -0.9f)
            return false;   // ほぼ折り返し
         // 内側の交点までの線分方向の長さ (hw * tan(θ/2)) が前後の線分に収まること
         const float t = hw * std::sqrt((1.0f - c) / (1.0f + c));
         if (t > seg_len(i0) || t > seg_len(i1))
            return false;
         const float k = 1.0f / (1.0f + c);
         const pt m{(n0.x + n1.x) * k, (n0.y + n1.y) * k};   // 交点へのずれ
         const float cross = n0.x * n1.y - n0.y * n1.x;     // 正なら + 側が内側
         if (cross > 0)
         {
            _cl.push_back({v.x + m.x, v.y + m.y});
            _cr.push_back({v.x - n0.x, v.y - n0.y});
            _cr.push_back({v.x - n1.x, v.y - n1.y});
         }
         else
         {
            _cl.push_back({v.x + n0.x, v.y + n0.y});
            _cl.push_back({v.x + n1.x, v.y + n1.y});
            _cr.push_back({v.x - m.x, v.y - m.y});
         }
         return true;
      };
      if (closed)
      {
         for (std::size_t i = 0; i < n; ++i)
            if (!join(i, (i + nseg - 1) % nseg, i))
               return false;
         // 左の縁と、逆向きにした右の縁を別々の多角形に (間の帯が塗られる)
         std::reverse(_cr.begin(), _cr.end());
         add_polygon(_cl, false);
         add_polygon(_cr, false);
         return true;
      }
      // 開いた線: 四角の線端 (端の線分を半分の太さだけ延ばす)
      auto ext = [&](std::size_t si) {
         pt const& a = p[si];
         pt const& b = p[si + 1];
         const float l = len2d(b.x - a.x, b.y - a.y);
         return pt{(b.x - a.x) / l * hw, (b.y - a.y) / l * hw};
      };
      const pt e0 = ext(0), e1 = ext(nseg - 1);
      const pt s0{p[0].x - e0.x, p[0].y - e0.y};
      const pt s1{p[n - 1].x + e1.x, p[n - 1].y + e1.y};
      _cl.push_back({s0.x + nrm[0].x, s0.y + nrm[0].y});
      _cr.push_back({s0.x - nrm[0].x, s0.y - nrm[0].y});
      for (std::size_t i = 1; i + 1 < n; ++i)
         if (!join(i, i - 1, i))
            return false;
      _cl.push_back({s1.x + nrm[nseg - 1].x, s1.y + nrm[nseg - 1].y});
      _cr.push_back({s1.x - nrm[nseg - 1].x, s1.y - nrm[nseg - 1].y});
      // 左の縁を進み、右の縁を戻る 1 つの多角形
      for (auto it = _cr.rbegin(); it != _cr.rend(); ++it)
         _cl.push_back(*it);
      add_polygon(_cl, false);
      return true;
   }

   // 線分ごとの四角形 + 面取りの角の三角形の和集合 (どんな形でも正しいが辺が多い)
   void soft_raster::stroke_quads(std::vector<pt> const& p, std::vector<pt> const& nrm, bool closed, float hw)
   {
      const std::size_t n = p.size();
      const std::size_t nseg = nrm.size();
      std::vector<pt> quad(4), tri(3);
      for (std::size_t i = 0; i < nseg; ++i)
      {
         pt a0 = p[i], a1 = p[(i + 1) % n];
         if (!closed)
         {
            // 四角の線端: 端の線分を半分の太さだけ延ばす
            float dx = a1.x - a0.x, dy = a1.y - a0.y, l = len2d(dx, dy);
            float ex = dx / l * hw, ey = dy / l * hw;
            if (i == 0) { a0.x -= ex; a0.y -= ey; }
            if (i == nseg - 1) { a1.x += ex; a1.y += ey; }
         }
         pt const& nv = nrm[i];
         quad[0] = { a0.x + nv.x, a0.y + nv.y };
         quad[1] = { a1.x + nv.x, a1.y + nv.y };
         quad[2] = { a1.x - nv.x, a1.y - nv.y };
         quad[3] = { a0.x - nv.x, a0.y - nv.y };
         add_polygon(quad, true);
      }
      // 面取りの角: 頂点で前後の線分の外側をつなぐ三角形
      const std::size_t first = closed ? 0 : 1;
      const std::size_t last = closed ? n : n - 1;
      for (std::size_t i = first; i < last; ++i)
      {
         pt const& v = p[i];
         pt const& n0 = nrm[(i + nseg - 1) % nseg];
         pt const& n1 = nrm[i % nseg];
         for (float sgn : {1.0f, -1.0f})
         {
            tri[0] = v;
            tri[1] = { v.x + sgn * n0.x, v.y + sgn * n0.y };
            tri[2] = { v.x + sgn * n1.x, v.y + sgn * n1.y };
            add_polygon(tri, true);
         }
      }
   }

   void soft_raster::stroke(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                            vg::point const* pts, std::size_t npts, vg::matrix const& m, float width,
                            std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a)
   {
      flatten(cmds, ncmds, pts, npts, m);
      _edges.clear();
      _bx0 = _by0 = 1e30f; _bx1 = _by1 = -1e30f;
      // 線の太さは変換の拡大率で (回転・拡大のみを想定)
      const float scale = std::sqrt(std::fabs(m.e11 * m.e22 - m.e12 * m.e21));
      const float hw = 0.5f * width * scale;
      if (hw <= 0) return;
      for (auto& s : _subs)
      {
         // 同じ点の連続を落とす
         auto& p = _sp;
         p.clear();
         for (auto const& q : s.p)
            if (p.empty() || std::fabs(q.x - p.back().x) > 1e-4f || std::fabs(q.y - p.back().y) > 1e-4f)
               p.push_back(q);
         if (s.closed && p.size() > 2 && std::fabs(p.front().x - p.back().x) < 1e-4f
             && std::fabs(p.front().y - p.back().y) < 1e-4f)
            p.pop_back();
         const std::size_t n = p.size();
         if (n < 2) continue;
         const bool closed = s.closed && n > 2;
         const std::size_t nseg = closed ? n : n - 1;
         auto& nrm = _nrm;
         nrm.resize(nseg);
         for (std::size_t i = 0; i < nseg; ++i)
         {
            pt const& a0 = p[i];
            pt const& a1 = p[(i + 1) % n];
            float dx = a1.x - a0.x, dy = a1.y - a0.y, l = len2d(dx, dy);
            nrm[i] = { -dy / l * hw, dx / l * hw };
         }
         const std::size_t mark = _edges.size();
         const float bx0 = _bx0, by0 = _by0, bx1 = _bx1, by1 = _by1;
         if (!stroke_contour(p, nrm, closed, hw))
         {
            _edges.resize(mark);   // 途中まで積んだ輪郭を捨てて四角形で
            _bx0 = bx0; _by0 = by0; _bx1 = bx1; _by1 = by1;
            stroke_quads(p, nrm, closed, hw);
         }
      }
      render(t, r, g, b, a);
   }

   void soft_raster::stroke(soft_target const& t, vg::path_command const* cmds, std::size_t ncmds,
                            vg::point const* pts, std::size_t npts, vg::matrix const& m, float width,
                            soft_gradient const& grad)
   {
      _grad = &grad;
      stroke(t, cmds, ncmds, pts, npts, m, width, 0, 0, 0, 255);
      _grad = nullptr;
   }
}

namespace cycfi { namespace elements { namespace detail
{
   namespace
   {
      // ThorVG の INTERPOLATE / ALPHA_BLEND と同じ整数演算
      inline std::uint32_t lerp_argb(std::uint32_t s, std::uint32_t d, std::uint8_t a)
      {
         return (((((((s >> 8) & 0xff00ff) - ((d >> 8) & 0xff00ff)) * a) + (d & 0xff00ff00)) & 0xff00ff00)
              + ((((((s & 0xff00ff) - (d & 0xff00ff)) * a) >> 8) + (d & 0xff00ff)) & 0xff00ff));
      }
      inline std::uint32_t scale_argb(std::uint32_t c, std::uint32_t a)
      {
         ++a;
         return (((((c >> 8) & 0x00ff00ff) * a) & 0xff00ff00) + ((((c & 0x00ff00ff) * a) >> 8) & 0x00ff00ff));
      }

      // 双一次 (sx, sy は画素の左上を 0 とする座標)
      inline std::uint32_t sample_up(std::uint32_t const* img, int stride, int w, int h, float sx, float sy)
      {
         int rx = int(sx), ry = int(sy);
         if (sx < 0) rx = 0;
         if (sy < 0) ry = 0;
         if (rx >= w) rx = w - 1;
         if (ry >= h) ry = h - 1;
         const int rx2 = std::min(rx + 1, w - 1), ry2 = std::min(ry + 1, h - 1);
         const std::uint8_t dx = sx > 0.0f ? std::uint8_t(std::min(255.0f, (sx - rx) * 255.0f)) : 0;
         const std::uint8_t dy = sy > 0.0f ? std::uint8_t(std::min(255.0f, (sy - ry) * 255.0f)) : 0;
         const std::uint32_t c1 = img[rx + std::size_t(ry) * stride], c2 = img[rx2 + std::size_t(ry) * stride];
         const std::uint32_t c3 = img[rx + std::size_t(ry2) * stride], c4 = img[rx2 + std::size_t(ry2) * stride];
         return lerp_argb(lerp_argb(c4, c3, dx), lerp_argb(c2, c1, dx), dy);
      }

      // 2n x 2n の平均 (n / 2 + 1 おきに拾う。ThorVG と同じ)
      inline std::uint32_t sample_down(std::uint32_t const* img, int stride, int w, int h, float sx, float sy, int n)
      {
         int minx = int(sx) - n, maxx = int(sx) + n;
         const int my = int(std::nearbyint(sy));
         int miny = my - n, maxy = my + n;
         if (minx < 0) minx = 0;
         if (maxx > w) maxx = w;
         if (miny < 0) miny = 0;
         if (maxy > h) maxy = h;
         const int inc = n / 2 + 1;
         std::size_t c[4] = {0, 0, 0, 0};
         std::size_t cnt = 0;
         for (int y = miny; y < maxy; y += inc)
            for (int x = minx; x < maxx; x += inc)
            {
               const std::uint32_t p = img[x + std::size_t(y) * stride];
               c[0] += p >> 24; c[1] += (p >> 16) & 0xff; c[2] += (p >> 8) & 0xff; c[3] += p & 0xff;
               ++cnt;
            }
         if (!cnt) return 0;
         return std::uint32_t(c[0] / cnt) << 24 | std::uint32_t(c[1] / cnt) << 16
              | std::uint32_t(c[2] / cnt) << 8 | std::uint32_t(c[3] / cnt);
      }

      inline float overlap(float a0, float a1, float b0, float b1)
      {
         return std::max(0.0f, std::min(a1, b1) - std::max(a0, b0));
      }
   }

   void scale_image(std::uint32_t const* src, int sw, int sh, int sstride,
                    float ax, float ay, float fx, float fy,
                    std::uint32_t* dst, int dw, int dh)
   {
      if (sw <= 0 || sh <= 0 || ax <= 0 || ay <= 0) return;
      if (ax == 1.0f && ay == 1.0f)
      {
         // 平行移動だけ: 整数画素へ丸めて写す (ThorVG の direct と同じ)
         const int ox = int(std::nearbyint(fx)), oy = int(std::nearbyint(fy));
         for (int y = 0; y < dh; ++y)
         {
            const int iy = y - oy;
            if (iy < 0 || iy >= sh) continue;
            for (int x = 0; x < dw; ++x)
            {
               const int ix = x - ox;
               if (ix >= 0 && ix < sw) dst[std::size_t(y) * dw + x] = src[ix + std::size_t(iy) * sstride];
            }
         }
         return;
      }
      const float scale = std::fabs(ax - ay) > 0.01f ? 1.0f : ax;
      const bool down = scale < 0.5f;
      int n = int(0.5f / scale);
      if (n == 0) n = 1;
      const float ix = 1.0f / ax, iy = 1.0f / ay;
      const float rx0 = fx, rx1 = fx + sw * ax, ry0 = fy, ry1 = fy + sh * ay;
      for (int y = 0; y < dh; ++y)
      {
         const float sy = (y - fy) * iy - 0.49f;
         if (sy <= -0.5f || int(sy + 0.5f) >= sh) continue;
         const float cy = overlap(float(y), float(y + 1), ry0, ry1);
         if (cy <= 0) continue;
         for (int x = 0; x < dw; ++x)
         {
            const float sx = (x - fx) * ix - 0.49f;
            if (sx <= -0.5f || int(sx + 0.5f) >= sw) continue;
            const float cov = overlap(float(x), float(x + 1), rx0, rx1) * cy;
            if (cov <= 0) continue;
            std::uint32_t c = down ? sample_down(src, sstride, sw, sh, sx, sy, n)
                                   : sample_up(src, sstride, sw, sh, sx, sy);
            const std::uint32_t a = std::uint32_t(cov * 255.0f + 0.5f);
            if (a < 255) c = scale_argb(c, a);
            dst[std::size_t(y) * dw + x] = c;
         }
      }
   }

   void draw_image_affine(soft_target const& t, soft_rect const& bounds,
                          std::uint32_t const* src, int sw, int sh, int sstride,
                          float i11, float i12, float i13, float i21, float i22, float i23,
                          std::uint32_t ga)
   {
      if (sw <= 0 || sh <= 0 || !ga) return;
      const int x0 = std::max({bounds.x0, t.clip.x0, 0}), x1 = std::min({bounds.x1, t.clip.x1, t.width});
      const int y0 = std::max({bounds.y0, t.clip.y0, 0}), y1 = std::min({bounds.y1, t.clip.y1, t.height});
      if (x0 >= x1 || y0 >= y1) return;
      // 1 画素が画像の上で占める幅 (縁の薄め方と縮小の判定に使う)
      const float fu = std::fabs(i11) + std::fabs(i12), fv = std::fabs(i21) + std::fabs(i22);
      const float foot = std::max(std::sqrt(i11 * i11 + i21 * i21), std::sqrt(i12 * i12 + i22 * i22));
      const bool down = foot > 2.0f;
      int n = int(0.5f * foot);
      if (n == 0) n = 1;
      static thread_local std::vector<std::uint32_t> row;
      row.resize(std::size_t(x1 - x0));
      for (int y = y0; y < y1; ++y)
      {
         const float py = float(y) + 0.5f;
         bool any = false;
         for (int x = x0; x < x1; ++x)
         {
            const float px = float(x) + 0.5f;
            const float u = i11 * px + i12 * py + i13, v = i21 * px + i22 * py + i23;
            std::uint32_t c = 0;
            // 縁: 画素の中心から画像の端までの距離を画素の幅で割って薄める
            const float cu = std::clamp(std::min(u, sw - u) / fu + 0.5f, 0.0f, 1.0f);
            const float cv = std::clamp(std::min(v, sh - v) / fv + 0.5f, 0.0f, 1.0f);
            const float cov = cu * cv;
            if (cov > 0.0f)
            {
               // 取る位置は画素の左上を写した点 (ThorVG と同じ)
               const float su = u + 0.5f * (i11 + i12), sv = v + 0.5f * (i21 + i22);
               c = down ? sample_down(src, sstride, sw, sh, su, sv, n)
                        : sample_up(src, sstride, sw, sh, su, sv);
               const std::uint32_t a = std::uint32_t(cov * 255.0f + 0.5f);
               if (a < 255) c = scale_argb(c, a);
               any |= c != 0;
            }
            row[std::size_t(x - x0)] = c;
         }
         if (any)
            blend_premul_span(t.pixels + std::size_t(y) * t.stride + x0, row.data(), x1 - x0, ga);
      }
   }
}}}
