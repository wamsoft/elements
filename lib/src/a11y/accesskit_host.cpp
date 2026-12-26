/*=============================================================================
   Copyright (c) 2026 Go Watanabe

   Distributed under the MIT License [ https://opensource.org/licenses/MIT ]
=============================================================================*/
#include <elements/a11y/accesskit_host.hpp>
// ELEMENTS_A11Y_NO_VIEW: built into a host that has its own UI and none of
// Elements' views. This file and support/a11y.cpp are then all it needs.
#if !defined(ELEMENTS_A11Y_NO_VIEW)
# include <elements/view.hpp>
#endif

#include <accesskit.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
# include <windows.h>
# include <commctrl.h>
#endif

#if defined(ELEMENTS_HOST_UI_LIBRARY_SDL)
# include <SDL3/SDL.h>
#endif

#if defined(__APPLE__)
# include <TargetConditionals.h>
# include <objc/message.h>
# include <objc/runtime.h>
# if TARGET_OS_OSX
#  define ELEMENTS_A11Y_MACOS 1
# elif TARGET_OS_IOS
#  define ELEMENTS_A11Y_IOS 1
# endif
#endif

#if (defined(__linux__) || defined(__DragonFly__) || defined(__FreeBSD__) \
   || defined(__NetBSD__) || defined(__OpenBSD__)) && !defined(__ANDROID__)
# define ELEMENTS_A11Y_UNIX 1
#endif

namespace cycfi::elements::a11y
{
   namespace
   {
      constexpr accesskit_node_id root_gid = 1;
      constexpr std::uint64_t local_mask = (std::uint64_t(1) << 56) - 1;

      // Slot-qualified id: the top byte carries the slot.
      accesskit_node_id gid(int slot, node_id local)
      {
         return (std::uint64_t(slot + 1) << 56) | (local & local_mask);
      }

      accesskit_role to_ak(role r)
      {
         switch (r)
         {
            case role::none:
            case role::generic:              return ACCESSKIT_ROLE_GROUP;
            case role::window:               return ACCESSKIT_ROLE_WINDOW;
            case role::dialog:               return ACCESSKIT_ROLE_DIALOG;
            case role::label:                return ACCESSKIT_ROLE_LABEL;
            case role::heading:              return ACCESSKIT_ROLE_HEADING;
            case role::image:                return ACCESSKIT_ROLE_IMAGE;
            case role::button:
            case role::toggle_button:        return ACCESSKIT_ROLE_BUTTON;
            case role::check_box:            return ACCESSKIT_ROLE_CHECK_BOX;
            case role::radio_button:         return ACCESSKIT_ROLE_RADIO_BUTTON;
            case role::tab:                  return ACCESSKIT_ROLE_TAB;
            case role::slider:               return ACCESSKIT_ROLE_SLIDER;
            case role::spin_button:          return ACCESSKIT_ROLE_SPIN_BUTTON;
            case role::menu_item:            return ACCESSKIT_ROLE_MENU_ITEM;
            case role::text_input:           return ACCESSKIT_ROLE_TEXT_INPUT;
            case role::multiline_text_input: return ACCESSKIT_ROLE_MULTILINE_TEXT_INPUT;
            case role::progress_indicator:   return ACCESSKIT_ROLE_PROGRESS_INDICATOR;
            case role::status:               return ACCESSKIT_ROLE_STATUS;
            case role::list:                 return ACCESSKIT_ROLE_LIST;
            case role::list_item:            return ACCESSKIT_ROLE_LIST_ITEM;
            case role::combo_box:            return ACCESSKIT_ROLE_COMBO_BOX;
         }
         return ACCESSKIT_ROLE_GROUP;
      }

      // Static text: AccessKit takes a label's text as the value (only the
      // Label role names itself from its value). Everything else, a status
      // (live region) and a heading included, is named. A live region must
      // be: the Windows adapter raises LiveRegionChanged only when the name
      // changes, so a status carrying its text as the value is never read.
      bool is_text_role(role r)
      {
         return r == role::label;
      }
   }

   ////////////////////////////////////////////////////////////////////////////
   struct accesskit_host::impl : std::enable_shared_from_this<accesskit_host::impl>
   {
      struct slot_data
      {
         int                  z = 0;
         bool                 modal = false;
         a11y::transform      xf;
         perform_function     perform;
         snapshot_function    snapshot_now;
         transform_function   get_transform;
         snapshot             snap;
         bool                 has_snap = false;
      };

      std::mutex              mtx;
      std::map<int, slot_data> slots;
      std::string             window_label;
      std::atomic<bool>       active{false};
      std::function<void(bool)> active_changed;
      bool                    need_full = true;
      std::vector<std::pair<int, node>> pending;
      std::unordered_map<accesskit_node_id, std::pair<int, node_id>> reverse;
      // TextRun nodes (edit fields): run -> (slot, edit field, run index)
      struct run_ref { int slot; node_id field; std::uint32_t index; };
      std::unordered_map<accesskit_node_id, run_ref> run_reverse;
      bool                    factory_called = false;
      bool                    ui_thread_activation = true;
      std::function<void()>   cleanup;

#if defined(_WIN32)
      HWND                          hwnd = nullptr;
      accesskit_windows_adapter*    adapter = nullptr;
#elif defined(ELEMENTS_A11Y_MACOS)
      accesskit_macos_subclassing_adapter* adapter = nullptr;
      void*                         nswindow = nullptr;
#elif defined(ELEMENTS_A11Y_IOS)
      accesskit_ios_subclassing_adapter* adapter = nullptr;
      void*                         uiview = nullptr;
      void*                         uiwindow = nullptr;   // attach_sdl: follow its root view
#elif defined(__ANDROID__)
      accesskit_android_adapter*    adapter = nullptr;
      std::mutex                    adapter_mtx;    // used on the UI thread, freed by the owner
      std::function<void()>         request_update;
      std::atomic<bool>             ever_activated{false};
      accesskit_node_id             last_focus = 0;     // build_delta: the focus last sent
#elif defined(ELEMENTS_A11Y_UNIX)
      accesskit_unix_adapter*       adapter = nullptr;
#endif

      // ---- composition (callers hold mtx) --------------------------------

      std::vector<std::pair<int, slot_data*>> visible_slots()
      {
         std::vector<std::pair<int, slot_data*>> v;
         for (auto& [k, s] : slots)
            v.emplace_back(k, &s);
         std::stable_sort(v.begin(), v.end(),
            [](auto const& a, auto const& b) { return a.second->z < b.second->z; });
         // A modal slot hides everything below it.
         for (std::size_t i = v.size(); i-- > 0;)
         {
            if (v[i].second->modal)
            {
               v.erase(v.begin(), v.begin() + std::ptrdiff_t(i));
               break;
            }
         }
         return v;
      }

      accesskit_node_id focus_gid(std::vector<std::pair<int, slot_data*>> const& vis)
      {
         for (std::size_t i = vis.size(); i-- > 0;)
         {
            auto const& s = *vis[i].second;
            if (s.has_snap && s.snap.focus && s.snap.focus != s.snap.root)
               return gid(vis[i].first, s.snap.focus);
         }
         return root_gid;
      }

      accesskit_node* convert(node const& n, int slot, a11y::transform const& xf)
      {
         auto* a = accesskit_node_new(to_ak(n.role));
         if (!n.name.empty())
         {
            if (is_text_role(n.role))
               accesskit_node_set_value(a, n.name.c_str());
            else
               accesskit_node_set_label(a, n.name.c_str());
         }
         if (!n.description.empty())
            accesskit_node_set_description(a, n.description.c_str());
         // An edit field always has a value, even empty (UIA offers the Value
         // pattern only when there is one).
         bool edit = n.role == role::text_input || n.role == role::multiline_text_input;
         if ((!n.value.empty() || edit) && !is_text_role(n.role))
            accesskit_node_set_value(a, n.value.c_str());
         if (n.num_value)
            accesskit_node_set_numeric_value(a, *n.num_value);
         if (n.num_min)
            accesskit_node_set_min_numeric_value(a, *n.num_min);
         if (n.num_max)
            accesskit_node_set_max_numeric_value(a, *n.num_max);
         if (n.num_step)
            accesskit_node_set_numeric_value_step(a, *n.num_step);

         switch (n.role)
         {
            case role::check_box:
            case role::radio_button:
            case role::toggle_button:
               accesskit_node_set_toggled(a, n.has(state::checked)
                  ? ACCESSKIT_TOGGLED_TRUE : ACCESSKIT_TOGGLED_FALSE);
               break;
            case role::tab:
            case role::menu_item:
            case role::list_item:
               accesskit_node_set_selected(a, n.has(state::selected));
               break;
            case role::combo_box:
               accesskit_node_set_expanded(a, n.has(state::expanded));
               break;
            default:
               break;
         }
         if (n.has(state::disabled))
            accesskit_node_set_disabled(a);
         if (n.has(state::read_only))
            accesskit_node_set_read_only(a);
         if (n.has(state::modal))
            accesskit_node_set_modal(a);
         if (n.live == live::polite)
            accesskit_node_set_live(a, ACCESSKIT_LIVE_POLITE);
         else if (n.live == live::assertive)
            accesskit_node_set_live(a, ACCESSKIT_LIVE_ASSERTIVE);

         if (n.actions & bit(action::focus))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_FOCUS);
         if (n.actions & bit(action::click))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_CLICK);
         if (n.role == role::combo_box && (n.actions & bit(action::click)))
            accesskit_node_add_action(a, n.has(state::expanded)
               ? ACCESSKIT_ACTION_COLLAPSE : ACCESSKIT_ACTION_EXPAND);
         if (n.actions & bit(action::increment))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_INCREMENT);
         if (n.actions & bit(action::decrement))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_DECREMENT);
         if (n.actions & bit(action::set_value))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_SET_VALUE);

         if (!n.bounds.is_empty())
         {
            accesskit_node_set_bounds(a, accesskit_rect{
               n.bounds.left * xf.sx + xf.tx, n.bounds.top * xf.sy + xf.ty,
               n.bounds.right * xf.sx + xf.tx, n.bounds.bottom * xf.sy + xf.ty});
         }
#if defined(__ANDROID__)
         else if (n.live != live::off)
         {
            // TalkBack does not speak a live region that has no area on
            // screen. Give an invisible one a single pixel at the slot origin.
            accesskit_node_set_bounds(a, accesskit_rect{xf.tx, xf.ty, xf.tx + 1, xf.ty + 1});
         }
#endif
         for (auto c : n.children)
            accesskit_node_push_child(a, gid(slot, c));

         // An edit field: its lines as TextRun children (pushed by
         // push_runs), and the caret / selection in them.
         for (std::size_t i = 0; i != n.text_runs.size(); ++i)
            accesskit_node_push_child(a, gid(slot, run_local(n.id, i)));
         if (n.selection && !n.text_runs.empty())
         {
            auto pos = [&](text_position p) {
               std::size_t r = std::min<std::size_t>(p.run, n.text_runs.size() - 1);
               return accesskit_text_position{gid(slot, run_local(n.id, r)), p.index};
            };
            accesskit_node_set_text_selection(a, accesskit_text_selection{
               pos(n.selection->anchor), pos(n.selection->focus)});
         }
         if (n.actions & bit(action::set_text_selection))
            accesskit_node_add_action(a, ACCESSKIT_ACTION_SET_TEXT_SELECTION);

         reverse[gid(slot, n.id)] = {slot, n.id};
         return a;
      }

      static node_id run_local(node_id field, std::size_t i)
      {
         return field * 0x9E3779B97F4A7C15ull + (i + 1) * 0xBF58476D1CE4E5B9ull;
      }

      // The TextRun nodes of an edit field (see a11y::text_run).
      void push_runs(accesskit_tree_update* u, node const& n, int slot, a11y::transform const& xf)
      {
         for (std::size_t i = 0; i != n.text_runs.size(); ++i)
         {
            auto const& r = n.text_runs[i];
            auto* a = accesskit_node_new(ACCESSKIT_ROLE_TEXT_RUN);
            accesskit_node_set_value(a, r.text.c_str());
            accesskit_node_set_bounds(a, accesskit_rect{
               r.bounds.left * xf.sx + xf.tx, r.bounds.top * xf.sy + xf.ty,
               r.bounds.right * xf.sx + xf.tx, r.bounds.bottom * xf.sy + xf.ty});
            if (!r.char_lengths.empty())
               accesskit_node_set_character_lengths(a, r.char_lengths.size(), r.char_lengths.data());
            if (!r.char_positions.empty())
            {
               std::vector<float> pos(r.char_positions), w(r.char_widths);
               for (auto& v : pos) v *= xf.sx;
               for (auto& v : w) v *= xf.sx;
               accesskit_node_set_character_positions(a, pos.size(), pos.data());
               accesskit_node_set_character_widths(a, w.size(), w.data());
            }
            if (!r.word_starts.empty())
               accesskit_node_set_word_starts(a, r.word_starts.size(), r.word_starts.data());
            accesskit_node_set_text_direction(a, ACCESSKIT_TEXT_DIRECTION_LEFT_TO_RIGHT);
            auto g = gid(slot, run_local(n.id, i));
            accesskit_tree_update_push_node(u, g, a);
            run_reverse[g] = {slot, n.id, std::uint32_t(i)};
         }
      }

      accesskit_node* root_node(std::vector<std::pair<int, slot_data*>> const& vis)
      {
         auto* r = accesskit_node_new(ACCESSKIT_ROLE_WINDOW);
         std::string label = window_label;
         for (auto const& [k, s] : vis)
         {
            if (!s->has_snap || s->snap.nodes.empty())
               continue;
            auto const& sroot = s->snap.nodes[0];
            if (label.empty())
               label = sroot.name;
            for (auto c : sroot.children)
               accesskit_node_push_child(r, gid(k, c));
         }
         if (!label.empty())
            accesskit_node_set_label(r, label.c_str());
         return r;
      }

      accesskit_tree_update* build_full()
      {
         auto vis = visible_slots();
         std::size_t count = 1;
         for (auto const& [k, s] : vis)
            count += s->has_snap ? s->snap.nodes.size() : 0;

         reverse.clear();
         run_reverse.clear();
         auto* u = accesskit_tree_update_with_capacity_and_focus(count, focus_gid(vis));
         auto* info = accesskit_tree_info_new(root_gid);
         accesskit_tree_info_set_toolkit_name(info, "Elements");
         accesskit_tree_update_set_tree_info(u, info);
         accesskit_tree_update_push_node(u, root_gid, root_node(vis));
         for (auto const& [k, s] : vis)
         {
            if (!s->has_snap)
               continue;
            for (std::size_t i = 1; i < s->snap.nodes.size(); ++i)
            {
               auto const& n = s->snap.nodes[i];
               accesskit_tree_update_push_node(u, gid(k, n.id), convert(n, k, s->xf));
               push_runs(u, n, k, s->xf);
            }
         }
         need_full = false;
         pending.clear();
         return u;
      }

      accesskit_tree_update* build_delta()
      {
         if (need_full)
            return build_full();
         auto vis = visible_slots();
         auto const focus = focus_gid(vis);
#if defined(__ANDROID__)
         // TalkBack stops speaking to read a newly focused item. When an
         // action both moves the focus and fills a live region (a button that
         // announces), the announcement would be cut off at once: send the
         // live regions in the next update, after the focus change.
         std::vector<std::pair<int, node>> later;
         {
            bool other = focus != last_focus;
            for (auto const& [k, n] : pending)
               other = other || n.live == live::off;
            if (other)
            {
               auto mid = std::stable_partition(pending.begin(), pending.end(),
                  [](auto const& p) { return p.second.live == live::off; });
               later.assign(std::make_move_iterator(mid), std::make_move_iterator(pending.end()));
               pending.erase(mid, pending.end());
            }
         }
         last_focus = focus;
#endif
         auto* u = accesskit_tree_update_with_capacity_and_focus(
            pending.size() + 1, focus);
         accesskit_tree_update_push_node(u, root_gid, root_node(vis));
         for (auto const& [k, n] : pending)
         {
            auto it = slots.find(k);
            if (it == slots.end() || !it->second.has_snap || n.id == it->second.snap.root)
               continue;
            bool shown = std::any_of(vis.begin(), vis.end(),
               [k = k](auto const& p) { return p.first == k; });
            if (!shown)
               continue;
            accesskit_tree_update_push_node(u, gid(k, n.id), convert(n, k, it->second.xf));
            push_runs(u, n, k, it->second.xf);
         }
         pending.clear();
#if defined(__ANDROID__)
         pending = std::move(later);
#endif
         return u;
      }

      // ---- AccessKit callbacks -------------------------------------------

      static accesskit_tree_update* on_activate(void* ud)
      {
         auto* self = static_cast<impl*>(ud);
#if defined(__ANDROID__)
         self->ever_activated = true;
#endif
         const bool was = self->active.exchange(true);
         if (!was && self->active_changed)
            self->active_changed(true);

         // On Windows, macOS and iOS this runs on the UI thread: ask the sources
         // for their tree right now, so the first answer is complete.
         if (self->ui_thread_activation)
         {
            std::vector<std::pair<int, snapshot_function>> ask;
            {
               std::lock_guard lock(self->mtx);
               for (auto& [k, s] : self->slots)
                  if (s.snapshot_now)
                     ask.emplace_back(k, s.snapshot_now);
            }
            std::vector<std::pair<int, snapshot>> got;
            for (auto& [k, f] : ask)
               got.emplace_back(k, f());
            std::lock_guard lock(self->mtx);
            for (auto& [k, snap] : got)
            {
               auto it = self->slots.find(k);
               if (it != self->slots.end())
               {
                  if (it->second.get_transform)
                     it->second.xf = it->second.get_transform();
                  it->second.snap = std::move(snap);
                  it->second.has_snap = true;
               }
            }
         }
         std::lock_guard lock(self->mtx);
         return self->build_full();
      }

      static accesskit_tree_update* on_update(void* ud)
      {
         auto* self = static_cast<impl*>(ud);
         std::lock_guard lock(self->mtx);
         self->factory_called = true;
         return self->build_delta();
      }

      static void on_deactivate(void* ud)
      {
         auto* self = static_cast<impl*>(ud);
         const bool was = self->active.exchange(false);
         if (was && self->active_changed)
            self->active_changed(false);
      }

      bool is_expanded(accesskit_node_id target)
      {
         std::lock_guard lock(mtx);
         auto r = reverse.find(target);
         if (r == reverse.end())
            return false;
         auto it = slots.find(r->second.first);
         auto const* n = it == slots.end() ? nullptr : it->second.snap.find(r->second.second);
         return n && n->has(state::expanded);
      }

      static void on_action(accesskit_action_request* req, void* ud)
      {
         auto* self = static_cast<impl*>(ud);
         std::optional<action> act;
         switch (req->action)
         {
            case ACCESSKIT_ACTION_FOCUS:      act = action::focus; break;
            case ACCESSKIT_ACTION_CLICK:      act = action::click; break;
            case ACCESSKIT_ACTION_EXPAND:
            case ACCESSKIT_ACTION_COLLAPSE:
               // Clicking a combo box toggles its list.
               if (self->is_expanded(req->target_node) != (req->action == ACCESSKIT_ACTION_EXPAND))
                  act = action::click;
               break;
            case ACCESSKIT_ACTION_INCREMENT:  act = action::increment; break;
            case ACCESSKIT_ACTION_DECREMENT:  act = action::decrement; break;
            case ACCESSKIT_ACTION_SET_VALUE:  act = action::set_value; break;
            case ACCESSKIT_ACTION_SET_TEXT_SELECTION: act = action::set_text_selection; break;
            default: break;
         }
         action_arg arg;
         auto target = req->target_node;
         if (req->data.has_value)
         {
            if (req->data.value.tag == ACCESSKIT_ACTION_DATA_NUMERIC_VALUE)
               arg.number = req->data.value.numeric_value;
            else if (req->data.value.tag == ACCESSKIT_ACTION_DATA_VALUE && req->data.value.value)
               arg.text = std::string(req->data.value.value);
            else if (req->data.value.tag == ACCESSKIT_ACTION_DATA_SET_TEXT_SELECTION)
            {
               // TextRun positions -> (run index, character) of the field
               auto const& ts = req->data.value.set_text_selection;
               std::lock_guard lock(self->mtx);
               auto a = self->run_reverse.find(ts.anchor.node);
               auto f = self->run_reverse.find(ts.focus.node);
               if (a != self->run_reverse.end() && f != self->run_reverse.end())
               {
                  arg.selection = text_selection{
                     {a->second.index, std::uint32_t(ts.anchor.character_index)},
                     {f->second.index, std::uint32_t(ts.focus.character_index)}};
                  // the request may target a run; act on its field
                  if (self->reverse.find(target) == self->reverse.end())
                     target = (std::uint64_t(a->second.slot + 1) << 56) | (a->second.field & local_mask);
               }
            }
         }
         accesskit_action_request_free(req);
         if (!act)
            return;
#if defined(_WIN32)
         // UIA calls in on its own threads. Hand the action to the window's
         // thread, so perform functions run where the UI lives and the
         // message also wakes a host that sleeps in its message loop.
         if (GetWindowThreadProcessId(self->hwnd, nullptr) != GetCurrentThreadId())
         {
            {
               std::lock_guard lock(self->mtx);
               self->posted.push_back({target, *act, std::move(arg)});
            }
            PostMessageW(self->hwnd, action_message(), 0, 0);
            return;
         }
#endif
         self->dispatch(target, *act, std::move(arg));
      }

      void dispatch(accesskit_node_id target, action act, action_arg arg)
      {
         perform_function perform;
         node_id local = 0;
         {
            std::lock_guard lock(mtx);
            auto r = reverse.find(target);
            if (r == reverse.end())
               return;
            auto it = slots.find(r->second.first);
            if (it == slots.end())
               return;
            perform = it->second.perform;
            local = r->second.second;
         }
         if (perform)
            perform(local, act, std::move(arg));
      }

      // ---- platform ------------------------------------------------------

#if defined(_WIN32)
      struct posted_action
      {
         accesskit_node_id target;
         action            act;
         action_arg        arg;
      };
      std::vector<posted_action> posted;

      static UINT action_message()
      {
         static UINT const msg = RegisterWindowMessageW(L"cycfi.elements.a11y.action");
         return msg;
      }

      static LRESULT CALLBACK subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
         UINT_PTR id, DWORD_PTR ref)
      {
         auto* self = reinterpret_cast<impl*>(ref);
         if (msg == action_message())
         {
            std::vector<posted_action> q;
            {
               std::lock_guard lock(self->mtx);
               q.swap(self->posted);
            }
            for (auto& a : q)
               self->dispatch(a.target, a.act, std::move(a.arg));
            return 0;
         }
         switch (msg)
         {
            case WM_GETOBJECT:
            {
               auto r = accesskit_windows_adapter_handle_wm_getobject(
                  self->adapter, wp, lp, &impl::on_activate, self);
               if (r.has_value)
                  return r.value;
               break;
            }
            case WM_SETFOCUS:
            case WM_KILLFOCUS:
               if (auto* ev = accesskit_windows_adapter_update_window_focus_state(
                     self->adapter, msg == WM_SETFOCUS))
                  accesskit_windows_queued_events_raise(ev);
               break;
            case WM_NCDESTROY:
               RemoveWindowSubclass(hwnd, &impl::subclass_proc, id);
               break;
         }
         return DefSubclassProc(hwnd, msg, wp, lp);
      }
#endif

      void attach(void* native_window)
      {
#if defined(_WIN32)
         // Not the subclassing adapter: it panics on a window that is
         // already visible, and hosts attach after showing the window.
         hwnd = static_cast<HWND>(native_window);
         adapter = accesskit_windows_adapter_new(hwnd, GetFocus() == hwnd,
            &impl::on_action, this);
         SetWindowSubclass(hwnd, &impl::subclass_proc, 0xE1A11, reinterpret_cast<DWORD_PTR>(this));
#elif defined(ELEMENTS_A11Y_MACOS)
         nswindow = native_window;
         adapter = accesskit_macos_subclassing_adapter_for_window(native_window,
            &impl::on_activate, this, &impl::on_action, this);
#elif defined(ELEMENTS_A11Y_IOS)
         // A UIView. Everything runs on the main thread here.
         uiview = native_window;
         if (uiview)
            adapter = accesskit_ios_subclassing_adapter_new(uiview,
               &impl::on_activate, this, &impl::on_action, this, &impl::on_deactivate, this);
#elif defined(__ANDROID__)
         (void)native_window;
         // Every call comes from the Android UI thread (android_*); the tree
         // is answered from the last snapshots the sources pushed.
         ui_thread_activation = false;
         adapter = accesskit_android_adapter_new();
#elif defined(ELEMENTS_A11Y_UNIX)
         (void)native_window;
         // Every handler runs on another thread here; the tree is answered
         // from the last snapshots the sources pushed.
         ui_thread_activation = false;
         adapter = accesskit_unix_adapter_new(&impl::on_activate, this,
            &impl::on_action, this, &impl::on_deactivate, this);
#else
         (void)native_window;
#endif
      }

      void detach()
      {
         if (cleanup)
            cleanup();
#if defined(_WIN32)
         if (adapter)
         {
            RemoveWindowSubclass(hwnd, &impl::subclass_proc, 0xE1A11);
            accesskit_windows_adapter_free(adapter);
         }
#elif defined(ELEMENTS_A11Y_MACOS)
         if (adapter)
            accesskit_macos_subclassing_adapter_free(adapter);
#elif defined(ELEMENTS_A11Y_IOS)
         if (adapter)
            accesskit_ios_subclassing_adapter_free(adapter);
#elif defined(__ANDROID__)
         {
            std::lock_guard lock(adapter_mtx);
            if (adapter)
               accesskit_android_adapter_free(adapter);
            adapter = nullptr;
         }
#elif defined(ELEMENTS_A11Y_UNIX)
         if (adapter)
            accesskit_unix_adapter_free(adapter);
#endif
         adapter = nullptr;
      }

#if defined(ELEMENTS_A11Y_IOS)
      // [[window rootViewController] view]
      static void* root_view(void* window)
      {
         if (!window)
            return nullptr;
         using fn = void* (*)(void*, SEL);
         auto send = reinterpret_cast<fn>(objc_msgSend);
         void* vc = send(window, sel_registerName("rootViewController"));
         return vc ? send(vc, sel_registerName("view")) : nullptr;
      }

      // SDL replaces the root view controller's view when it creates a GL or
      // Metal view; the adapter lives on one view instance, so move it.
      bool follow_root_view()
      {
         void* v = root_view(uiwindow);
         if (!v || v == uiview)
            return false;
         if (adapter)
            accesskit_ios_subclassing_adapter_free(adapter);
         adapter = nullptr;
         attach(v);
         std::lock_guard lock(mtx);
         pending.clear();
         need_full = true;
         return true;
      }
#endif

      void push()
      {
         if (!active)
            return;
         factory_called = false;
#if defined(_WIN32)
         if (adapter)
            if (auto* ev = accesskit_windows_adapter_update_if_active(adapter, &impl::on_update, this))
               accesskit_windows_queued_events_raise(ev);
#elif defined(ELEMENTS_A11Y_MACOS)
         if (adapter)
            if (auto* ev = accesskit_macos_subclassing_adapter_update_if_active(adapter, &impl::on_update, this))
               accesskit_macos_queued_events_raise(ev);
#elif defined(ELEMENTS_A11Y_IOS)
         if (adapter)
            if (auto* ev = accesskit_ios_subclassing_adapter_update_if_active(adapter, &impl::on_update, this))
               accesskit_ios_queued_events_raise(ev);
#elif defined(ELEMENTS_A11Y_UNIX)
         if (adapter)
            accesskit_unix_adapter_update_if_active(adapter, &impl::on_update, this);
#elif defined(__ANDROID__)
         // Only the UI thread may touch the adapter: it runs the factory
         // (android_update), and the not-listening check happens there.
         if (request_update)
            request_update();
         return;
#endif
         if (!factory_called)
         {
            // Not listening after all: start over with a full tree.
            std::lock_guard lock(mtx);
            pending.clear();
            need_full = true;
         }
      }
   };

   ////////////////////////////////////////////////////////////////////////////
   namespace
   {
      class slot_sink : public sink
      {
      public:

         slot_sink(std::weak_ptr<accesskit_host::impl> host, int slot)
          : _host(std::move(host))
          , _slot(slot)
         {}

         bool is_active() const override
         {
            auto h = _host.lock();
            return h && h->active;
         }

         void tree_changed(snapshot const& full, update const& delta) override
         {
            auto h = _host.lock();
            if (!h)
               return;
            accesskit_host::transform_function get_xf;
            {
               std::lock_guard lock(h->mtx);
               auto it = h->slots.find(_slot);
               if (it == h->slots.end())
                  return;
               get_xf = it->second.get_transform;
            }
            std::optional<a11y::transform> xf;
            if (get_xf)
               xf = get_xf();
            {
               std::lock_guard lock(h->mtx);
               auto it = h->slots.find(_slot);
               if (it == h->slots.end())
                  return;
               auto& s = it->second;
               if (xf && (xf->sx != s.xf.sx || xf->sy != s.xf.sy
                  || xf->tx != s.xf.tx || xf->ty != s.xf.ty))
               {
                  s.xf = *xf;
                  h->need_full = true;    // every bounds moves
               }
               s.snap = full;
               s.has_snap = true;
               if (!h->active)
               {
                  // Nobody listens yet (the source pushes anyway, e.g. for a
                  // speech log): keep the latest tree only; activation sends
                  // it in full.
                  h->pending.clear();
                  h->need_full = true;
                  return;
               }
               if (delta.full)
                  h->need_full = true;
               else if (!h->need_full)
                  for (auto const& n : delta.nodes)
                     h->pending.emplace_back(_slot, n);
            }
            h->push();
         }

      private:

         std::weak_ptr<accesskit_host::impl> _host;
         int                                 _slot;
      };
   }

   ////////////////////////////////////////////////////////////////////////////
   accesskit_host::accesskit_host()
    : _impl(std::make_shared<impl>())
   {}

   accesskit_host::~accesskit_host()
   {
      _impl->detach();
   }

   std::unique_ptr<accesskit_host> accesskit_host::attach(void* native_window)
   {
      std::unique_ptr<accesskit_host> h{new accesskit_host()};
      h->_impl->attach(native_window);
      return h;
   }

   std::shared_ptr<sink> accesskit_host::add_source(int slot, perform_function perform,
      snapshot_function snapshot_now, transform_function get_transform)
   {
      {
         std::lock_guard lock(_impl->mtx);
         auto& s = _impl->slots[slot];
         s.perform = std::move(perform);
         s.snapshot_now = std::move(snapshot_now);
         s.get_transform = std::move(get_transform);
         if (s.get_transform)
            s.xf = s.get_transform();
         _impl->need_full = true;
      }
      return std::make_shared<slot_sink>(_impl, slot);
   }

   void accesskit_host::remove_source(int slot)
   {
      {
         std::lock_guard lock(_impl->mtx);
         _impl->slots.erase(slot);
         _impl->need_full = true;
      }
      flush();
   }

   void accesskit_host::set_transform(int slot, a11y::transform xf)
   {
      std::lock_guard lock(_impl->mtx);
      auto it = _impl->slots.find(slot);
      if (it != _impl->slots.end())
      {
         it->second.xf = xf;
         _impl->need_full = true;
      }
   }

   void accesskit_host::set_z(int slot, int z)
   {
      std::lock_guard lock(_impl->mtx);
      auto it = _impl->slots.find(slot);
      if (it != _impl->slots.end() && it->second.z != z)
      {
         it->second.z = z;
         _impl->need_full = true;
      }
   }

   void accesskit_host::set_modal(int slot, bool modal)
   {
      std::lock_guard lock(_impl->mtx);
      auto it = _impl->slots.find(slot);
      if (it != _impl->slots.end() && it->second.modal != modal)
      {
         it->second.modal = modal;
         _impl->need_full = true;
      }
   }

   void accesskit_host::set_window_label(std::string label)
   {
      std::lock_guard lock(_impl->mtx);
      _impl->window_label = std::move(label);
   }

   void accesskit_host::window_focus(bool focused)
   {
#if defined(ELEMENTS_A11Y_MACOS)
      if (_impl->adapter)
         if (auto* ev = accesskit_macos_subclassing_adapter_update_view_focus_state(_impl->adapter, focused))
            accesskit_macos_queued_events_raise(ev);
#elif defined(ELEMENTS_A11Y_UNIX)
      if (_impl->adapter)
         accesskit_unix_adapter_update_window_focus_state(_impl->adapter, focused);
#else
      (void)focused;    // Windows: the subclass sees WM_SETFOCUS itself; iOS: always focused
#endif
   }

   void accesskit_host::window_bounds(rect outer, rect inner)
   {
#if defined(ELEMENTS_A11Y_UNIX)
      if (_impl->adapter)
         accesskit_unix_adapter_set_root_window_bounds(_impl->adapter,
            accesskit_rect{outer.left, outer.top, outer.right, outer.bottom},
            accesskit_rect{inner.left, inner.top, inner.right, inner.bottom});
#else
      (void)outer;
      (void)inner;
#endif
   }

   bool accesskit_host::is_active() const
   {
      return _impl->active;
   }

   void accesskit_host::on_active_changed(std::function<void(bool)> f)
   {
      _impl->active_changed = std::move(f);
   }

   float accesskit_host::native_scale() const
   {
#if defined(ELEMENTS_A11Y_MACOS)
      if (_impl->nswindow)
      {
         // [NSWindow backingScaleFactor]
         using fn = double (*)(void*, SEL);
         return float(reinterpret_cast<fn>(objc_msgSend)(
            _impl->nswindow, sel_registerName("backingScaleFactor")));
      }
#elif defined(ELEMENTS_A11Y_IOS)
      if (_impl->uiview)
      {
         // [UIView contentScaleFactor]: the adapter divides bounds by it
         using fn = double (*)(void*, SEL);
         return float(reinterpret_cast<fn>(objc_msgSend)(
            _impl->uiview, sel_registerName("contentScaleFactor")));
      }
#endif
      return 1.0f;
   }

   bool accesskit_host::refresh_native_view()
   {
#if defined(ELEMENTS_A11Y_IOS)
      return _impl->follow_root_view();
#else
      return false;
#endif
   }

#if defined(__ANDROID__)
   jobject accesskit_host::android_create_node_info(JNIEnv* env, jobject host, jint virtual_view_id)
   {
      std::lock_guard lock(_impl->adapter_mtx);
      if (!_impl->adapter)
         return nullptr;
      return accesskit_android_adapter_create_accessibility_node_info(_impl->adapter,
         &impl::on_activate, _impl.get(), env, host, virtual_view_id);
   }

   jobject accesskit_host::android_find_focus(JNIEnv* env, jobject host, jint focus_type)
   {
      std::lock_guard lock(_impl->adapter_mtx);
      if (!_impl->adapter)
         return nullptr;
      return accesskit_android_adapter_find_focus(_impl->adapter,
         &impl::on_activate, _impl.get(), env, host, focus_type);
   }

   // Raising the queued events sends AccessibilityEvents, and the framework
   // answers them by calling straight back into the View's node provider on
   // this thread. So the events are raised after the adapter is let go.

   bool accesskit_host::android_perform_action(JNIEnv* env, jobject host,
      jint virtual_view_id, jint action, jobject arguments)
   {
      accesskit_android_queued_events* ev = nullptr;
      {
         std::lock_guard lock(_impl->adapter_mtx);
         if (!_impl->adapter)
            return false;
         auto* pa = accesskit_android_platform_action_from_java(env, action, arguments);
         if (!pa)
            return false;
         ev = accesskit_android_adapter_perform_action(_impl->adapter,
            &impl::on_action, _impl.get(), virtual_view_id, pa);
         accesskit_android_platform_action_free(pa);
      }
      if (!ev)
         return false;
      accesskit_android_queued_events_raise(ev, env, host);
      return true;
   }

   bool accesskit_host::android_on_hover(JNIEnv* env, jobject host, jint action, jfloat x, jfloat y)
   {
      accesskit_android_queued_events* ev = nullptr;
      {
         std::lock_guard lock(_impl->adapter_mtx);
         if (!_impl->adapter)
            return false;
         ev = accesskit_android_adapter_on_hover_event(_impl->adapter,
            &impl::on_activate, _impl.get(), action, x, y);
      }
      if (!ev)
         return false;
      accesskit_android_queued_events_raise(ev, env, host);
      return true;
   }

   void accesskit_host::android_on_update_request(std::function<void()> request)
   {
      std::lock_guard lock(_impl->mtx);
      _impl->request_update = std::move(request);
   }

   void accesskit_host::android_update(JNIEnv* env, jobject host)
   {
      accesskit_android_queued_events* ev = nullptr;
      bool more = false;
      std::function<void()> request;
      {
         std::lock_guard alock(_impl->adapter_mtx);
         if (!_impl->adapter || !_impl->active)
            return;
         {
            std::lock_guard lock(_impl->mtx);
            _impl->factory_called = false;
         }
         ev = accesskit_android_adapter_update_if_active(_impl->adapter, &impl::on_update, _impl.get());
         std::lock_guard lock(_impl->mtx);
         if (!_impl->factory_called)
         {
            // Not listening after all: start over with a full tree.
            _impl->pending.clear();
            _impl->need_full = true;
         }
         more = !_impl->pending.empty();   // live regions held back by build_delta
         request = _impl->request_update;
      }
      if (ev)
         accesskit_android_queued_events_raise(ev, env, host);
      if (more && request)
         request();
   }

   void accesskit_host::android_set_enabled(bool enabled)
   {
      // Once activated the adapter keeps its tree and never asks again, so
      // a screen reader coming back resumes with a full update.
      if (enabled && !_impl->ever_activated)
         return;
      const bool was = _impl->active.exchange(enabled);
      if (was == enabled)
         return;
      {
         std::lock_guard lock(_impl->mtx);
         _impl->pending.clear();
         _impl->need_full = true;
      }
      if (_impl->active_changed)
         _impl->active_changed(enabled);
      if (enabled)
         _impl->push();
   }
#endif

   void accesskit_host::flush()
   {
      if (!_impl->active)
         return;
      _impl->push();
   }

   ////////////////////////////////////////////////////////////////////////////
   // Native Elements windows
   ////////////////////////////////////////////////////////////////////////////
#if defined(ELEMENTS_HOST_UI_LIBRARY_SDL)
   namespace
   {
      struct sdl_watch
      {
         accesskit_host*   host;
         SDL_WindowID      id;
         SDL_Window*       window;

         void update_bounds() const
         {
            int x, y, w, h, t = 0, l = 0, b = 0, r = 0;
            SDL_GetWindowPosition(window, &x, &y);
            SDL_GetWindowSize(window, &w, &h);
            SDL_GetWindowBordersSize(window, &t, &l, &b, &r);
            host->window_bounds(
               rect{float(x - l), float(y - t), float(x + w + r), float(y + h + b)},
               rect{float(x), float(y), float(x + w), float(y + h)});
         }

         static bool on_event(void* ud, SDL_Event* e)
         {
            auto* self = static_cast<sdl_watch*>(ud);
            if (e->type < SDL_EVENT_WINDOW_FIRST || e->type > SDL_EVENT_WINDOW_LAST
               || e->window.windowID != self->id)
               return true;
            switch (e->type)
            {
               case SDL_EVENT_WINDOW_FOCUS_GAINED: self->host->window_focus(true); break;
               case SDL_EVENT_WINDOW_FOCUS_LOST:   self->host->window_focus(false); break;
               case SDL_EVENT_WINDOW_SHOWN:
               case SDL_EVENT_WINDOW_MOVED:
               case SDL_EVENT_WINDOW_RESIZED:      self->update_bounds(); break;
               default: break;
            }
            return true;
         }
      };
   }
#endif

#if defined(ELEMENTS_HOST_UI_LIBRARY_SDL)
   std::unique_ptr<accesskit_host> accesskit_host::attach_sdl(SDL_Window* win)
   {
      auto props = SDL_GetWindowProperties(win);
      void* native = nullptr;
# if defined(_WIN32)
      native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
# elif defined(ELEMENTS_A11Y_MACOS)
      // SDL keeps the keyboard focus on its NSWindow subclass; forward the
      // focused-element query to the content view the adapter lives on.
      // The class is patched for the life of the process, and patching it
      // twice panics (attach_sdl again after the host was dropped).
      static bool const forwarder = [] {
         accesskit_macos_add_focus_forwarder_to_window_class("SDL3Window");
         return true;
      }();
      (void)forwarder;
      native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
# elif defined(ELEMENTS_A11Y_IOS)
      // The root view controller's view (see refresh_native_view).
      void* uiwindow = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
      native = impl::root_view(uiwindow);
# endif
      (void)props;
      auto h = attach(native);
# if defined(ELEMENTS_A11Y_IOS)
      h->_impl->uiwindow = uiwindow;
# endif

      auto watch = std::make_shared<sdl_watch>(sdl_watch{h.get(), SDL_GetWindowID(win), win});
      SDL_AddEventWatch(&sdl_watch::on_event, watch.get());
      watch->update_bounds();
      h->_impl->cleanup = [watch]() { SDL_RemoveEventWatch(&sdl_watch::on_event, watch.get()); };
      return h;
   }
#endif

#if !defined(ELEMENTS_A11Y_NO_VIEW)
   std::unique_ptr<accesskit_host> attach_accesskit(view& v)
   {
      std::unique_ptr<accesskit_host> h;
      accesskit_host::transform_function get_xf;

#if defined(ELEMENTS_HOST_UI_LIBRARY_WIN32)
      // The view's own child window takes the keyboard focus.
      HWND hwnd = v.host();
      h = accesskit_host::attach(hwnd);
      get_xf = [&v, hwnd]()
      {
         RECT rc;
         GetClientRect(hwnd, &rc);
         auto sz = v.size();
         float f = sz.x > 0 ? float(rc.right - rc.left) / sz.x : 1.0f;
         return a11y::transform{f, f, 0, 0};
      };
      {
         wchar_t title[256] = {};
         GetWindowTextW(GetAncestor(hwnd, GA_ROOT), title, 256);
         char utf8[768] = {};
         WideCharToMultiByte(CP_UTF8, 0, title, -1, utf8, sizeof utf8, nullptr, nullptr);
         if (v.a11y_name().empty())
            h->set_window_label(utf8);
      }
#elif defined(ELEMENTS_HOST_UI_LIBRARY_SDL)
      SDL_Window* win = v.host();
      h = accesskit_host::attach_sdl(win);
      get_xf = [&v, win]()
      {
         int w = 0, hh = 0;
# if defined(ELEMENTS_A11Y_UNIX)
         SDL_GetWindowSize(win, &w, &hh);            // AT-SPI: window coordinates
# else
         SDL_GetWindowSizeInPixels(win, &w, &hh);    // UIA / AppKit: pixels
# endif
         auto sz = v.size();
         float f = sz.x > 0 ? float(w) / sz.x : 1.0f;
         return a11y::transform{f, f, 0, 0};
      };
      if (v.a11y_name().empty())
         if (auto* t = SDL_GetWindowTitle(win))
            h->set_window_label(t);
#endif

      if (!h)
         return h;

      auto s = h->add_source(0,
         [&v](node_id id, action act, action_arg arg) { v.a11y_perform(id, act, std::move(arg)); },
         [&v]() { return v.a11y_snapshot(); },
         std::move(get_xf));
      v.a11y_sink(std::move(s));
      return h;
   }
#endif
}
