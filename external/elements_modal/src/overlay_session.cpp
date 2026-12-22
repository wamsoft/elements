//---------------------------------------------------------------------------
// elements_modal::overlay_session 実装
//
// run_modal が独立 SDL_Window を持つのに対し、 overlay_session は呼出側が
// 用意したサーフェスにダイアログを描画する低レベル API。 SDL_Window は持たず、
// イベントポンプも回さない。 呼出側が SDL イベントを on_xxx に流し、 毎フレーム
// render_to_buffer を呼ぶ形。
//
// 座標系:
//   - start() に渡す view_width/height は logical 座標 (= view extent)
//   - render_to_buffer に渡す buffer は pixel サイズ
//     (= view_width * pixel_scale × view_height * pixel_scale 想定)
//   - render_to_buffer に渡す surface_w/h は呼出側サーフェスの logical サイズ
//     (中央配置の基準)
//   - out_rect は surface logical 座標 (呼出側はこの位置に texture を貼る)
//   - on_mouse_* に渡す座標も surface logical (内部で last_rect を引いて view
//     local 座標に変換)
//---------------------------------------------------------------------------
#include "elements_modal/modal.h"
#include "elements_modal/animator.h"
#include "json_layout.h"
#include "em_platform.h"
#include "virtual_scroller.h"

#include <elements.hpp>
#include <elements/support/resource_loader.hpp>
#include <elements/support/render_sink.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <vector>

namespace ce = cycfi::elements;

namespace elements_modal {

namespace {

std::uint32_t decode_utf8(const char*& p, const char* end)
{
	if (p >= end) return 0;
	unsigned char c = static_cast<unsigned char>(*p++);
	if (c < 0x80) return c;
	std::uint32_t cp = 0;
	int extras = 0;
	if      ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extras = 1; }
	else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extras = 2; }
	else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extras = 3; }
	else return 0;
	for (int i = 0; i < extras; ++i) {
		if (p >= end) return 0;
		cp = (cp << 6) | (static_cast<unsigned char>(*p++) & 0x3F);
	}
	return cp;
}

//---------------------------------------------------------------------------
// named-action 入力バインド: 組込デフォルト標準バインド (3層の最下層)。
//
//   accept      : A (pad)         ※ Enter / 左click はネイティブ経路が実装
//   cancel      : Esc / B / 右click
//   focus_prev  : X (pad)         ※ Shift+Tab はネイティブ
//   focus_next  : Y (pad)         ※ Tab はネイティブ
//   nav_*       : (登録なし)      ※ 方向キー / dpad / 左stick は axis 機構
//   page_prev/next : LB / RB      ※ PageUp/Down キーはネイティブ (tab_view)
//   scroll_up/down : wheel        ※ 右stick(value) は axis 機構
//
// enter/tab/矢印/pgup/pgdn キー自体は「ネイティブ経路がその action の実装」
// なので登録しない (登録するとキー合成が自己再帰する。 is_identity_binding
// も参照)。
//---------------------------------------------------------------------------
const std::vector<action_binding>& builtin_default_bindings()
{
	static const std::vector<action_binding> defaults = [] {
		std::vector<action_binding> v;
		auto K = [&v](ce::key_code k, const char* a) {
			action_binding b;
			b.src = action_binding::source::key;
			b.key = k;
			b.action = a;
			v.push_back(std::move(b));
		};
		auto P = [&v](ce::pad_button p, const char* a) {
			action_binding b;
			b.src = action_binding::source::pad;
			b.pad = p;
			b.action = a;
			v.push_back(std::move(b));
		};
		auto M = [&v](ce::mouse_button::what m, const char* a) {
			action_binding b;
			b.src = action_binding::source::mouse;
			b.mbtn = m;
			b.action = a;
			v.push_back(std::move(b));
		};
		auto W = [&v](int dir, const char* a) {
			action_binding b;
			b.src = action_binding::source::wheel;
			b.wheel_dir = dir;
			b.action = a;
			v.push_back(std::move(b));
		};
		K(ce::key_code::escape,      "cancel");
		P(ce::pad_button::b,         "cancel");
		M(ce::mouse_button::right,   "cancel");
		P(ce::pad_button::a,         "accept");
		P(ce::pad_button::x,         "focus_prev");
		P(ce::pad_button::y,         "focus_next");
		P(ce::pad_button::lb,        "page_prev");
		P(ce::pad_button::rb,        "page_next");
		W(+1,                        "scroll_up");
		W(-1,                        "scroll_down");
		return v;
	}();
	return defaults;
}

// action のキー合成実装と同一のキーへのバインドか (= identity)。 これらは
// ネイティブ経路 (view::key の focus dispatch / arrow nav / tab_view の
// pgup/pgdn shortcut) が既に同じ意味を実装しているので、 shortcut 登録すると
// 「合成キー → shortcut → 再び合成」の無限ループになる。 登録スキップで
// ネイティブ経路に任せる。
bool is_identity_binding(const std::string& action, ce::key_code key, int mods)
{
	using k = ce::key_code;
	if (action == "accept")     return key == k::enter && mods == 0;
	if (action == "nav_left")   return key == k::left;
	if (action == "nav_right")  return key == k::right;
	if (action == "nav_up")     return key == k::up;
	if (action == "nav_down")   return key == k::down;
	if (action == "focus_next") return key == k::tab && mods == 0;
	if (action == "focus_prev") return key == k::tab && mods == ce::mod_shift;
	if (action == "page_prev")  return key == k::page_up;
	if (action == "page_next")  return key == k::page_down;
	return false;
}

// action 名 → SE カテゴリ ("se" ブロックのキー)。 個別 action 名での指定が
// あればそちらが優先される (play_se_for_action 参照)。
const char* action_se_category(const std::string& a)
{
	if (a == "cancel") return "cancel";
	if (a == "accept") return "accept";
	if (a.rfind("nav_", 0) == 0 || a.rfind("focus_", 0) == 0) return "nav";
	if (a.rfind("page_", 0) == 0)   return "page";
	if (a.rfind("scroll_", 0) == 0) return "scroll";
	return nullptr;
}

//---------------------------------------------------------------------------
// プロジェクト共通バインド (3層の中層): resource_base ごとに 1 回だけ
// "input_defaults.jsonc" をリソースローダ (Storages VFS 等) 経由で読み、
// 解析結果をキャッシュする。 ファイルが無ければ「無し」をキャッシュして
// 以後試さない (毎画面の起動コストゼロ)。 変更反映はアプリ再起動。
//---------------------------------------------------------------------------
const input_defaults_data* global_input_defaults(const std::string& resource_base)
{
	static std::mutex mtx;
	static std::map<std::string, input_defaults_data> cache;
	std::lock_guard<std::mutex> lk(mtx);
	auto it = cache.find(resource_base);
	if (it == cache.end()) {
		input_defaults_data d;
		// ホスト注入リゾルバがあればそちらで解決 (マルチルート探索等)。
		// キャッシュキーは resource_base のまま (origin 単位で 1 回)。
		std::string name = resource_base + "input_defaults.jsonc";
		if (const auto& r = get_resource_resolver()) {
			name = r("input_defaults.jsonc", resource_base);
		}
		try {
			auto bytes = ce::get_resource_loader().read(name);
			if (!bytes.empty()) {
				d = parse_input_defaults(
					std::string(bytes.begin(), bytes.end()));
			}
			em_logf("elements_modal: input defaults \"%s\": %s (%u bytes)",
			        name.c_str(), d.ok ? "loaded" : "not used",
			        static_cast<unsigned>(bytes.size()));
		} catch (...) {
			// ローダが missing を例外で表す実装でも「無し」として続行。
			em_logf("elements_modal: input defaults \"%s\": read threw",
			        name.c_str());
		}
		it = cache.emplace(resource_base, std::move(d)).first;
	}
	return it->second.ok ? &it->second : nullptr;
}

} // anonymous

//---------------------------------------------------------------------------
// PIMPL
//---------------------------------------------------------------------------
struct overlay_session::impl
{
	std::unique_ptr<ce::view> view;
	std::shared_ptr<ce::element> layout_root;
	result accumulated;

	bool started        = false;
	bool finished_      = false;

	// start() から初期フォーカスの確定 (次 idle) までの間に、 ホストが
	// focus_by_id() でフォーカス先を指定した。 確定時にこの指定を上書きしない。
	bool host_focus_requested_ = false;

	// 退場 (exit) 演出の再生中フラグ。 finish 要求時に exit 束縛があれば、
	// すぐ finished_ にせず exit 演出を再生し、 完了してから finished_ にする
	// (退場×遷移の協調)。 この間は入力を受け付けない (active() が false)。
	bool exiting_       = false;

	// JSON で "close_on_click": true が付いた button の id 集合。
	// このいずれかが click されると fire() 内で finished_=true にして
	// 終了状態にする。 含まれない button click は外部 callback だけ発火。
	std::set<std::string> close_button_ids;

	// view extent (logical)
	int view_w = 0;
	int view_h = 0;

	// 配置アンカー (0=左/上, 0.5=中央, 1=右/下) + サーフェス端からの余白 px。
	// JSON top-level "align" / "margin" から。 既定は中央。
	float anchor_x = 0.5f;
	float anchor_y = 0.5f;
	int   margin   = 0;

	// 配置 / 拡縮の基準 (JSON top-level "base")。 既定はウィンドウ全面。
	overlay_base placement_base = overlay_base::window;

	// logical → pixel 倍率 (canvas に渡す)
	float scale = 1.0f;

	// 直近の描画矩形 (surface logical 座標)。 入力座標補正に使う。
	render_rect last_rect{};

	// 入力 hover 用 last cursor (view local)
	ce::point last_cursor{0.0f, 0.0f};
	bool mouse_down = false;
	// 直前の press を消費したか。 release を揃えて消費するために覚える
	bool mouse_down_consumed = false;

	// 開いた直後の「置きっぱなしポインタ」から初期フォーカスを守るゲート。
	//
	// hover_focus が有効だとフォーカスはポインタに追従するが、 画面を開いた
	// 瞬間はユーザがその項目へポインタを「動かした」わけではなく、 直前の
	// 操作でたまたまそこに残っているだけ。 そのまま追従させると宣言した
	// initial_focus が即座に上書きされ、 開くたびに違う項目が選ばれる
	// (どこでボタンを押したかで決まってしまう)。
	// そこで start() で hover_focus をいったん切り、 **実際にポインタが
	// 動いたら** 元の設定へ戻す。 hover の見た目 (hilite) は切らないので
	// 「ポインタの下が光っているが、 選択は初期フォーカス」の状態になる。
	bool hover_gate      = false;   // ゲート中か (hover_focus を伏せている)
	bool hover_gate_seen = false;   // 基準位置を控えたか
	ce::point hover_gate_pos{0.0f, 0.0f};

	// 任意の外部 callback (ホスト側の event handler ブリッジ用など)
	event_callback external_cb;

	// ドラッグ通知の receiver スロット。 build 済みの widget が «中身» を見る
	// ので、 start() の前後どちらでも set_drag_callback() で差し替えられる。
	std::shared_ptr<drag_callback> drag_slot = std::make_shared<drag_callback>();

	// 値変更 SE の receiver スロット。 start() で play_change_se へつなぐ。
	// 中身は impl を指すので、 impl が先に消えても widget 側が呼ばないよう
	// デストラクタで空にする (スロット自体は widget と共有している)。
	std::shared_ptr<change_se_callback> se_change_slot =
		std::make_shared<change_se_callback>();
	~impl() { if (se_change_slot) *se_change_slot = nullptr; }

	// focus 変化に追従する「変数 → label set_text」の poll。 毎 render 前と
	// 主要な入力イベント処理後に呼ぶ。 JSON 側に vars_on_focus / text_var が
	// 一切ない場合は null。
	std::function<void()> focus_poll;

	// focus_link 装飾の要素 (フォーカス変化時にまとめてダーティにする)。
	std::vector<std::weak_ptr<ce::element>> focus_link_elements;

	// 毎フレーム状態を進める要素 (スムーズスクロールの一覧など)。
	std::vector<std::weak_ptr<frame_ticker>> frame_tickers;

	// JSON top-level "transitions" を読んだ辞書。 ランナが get_result の
	// action と照合して次画面を決める。
	std::map<std::string, transition_spec> transitions;

	// "target_var" を引いて行き先を埋めた写し (transitions() が返すもの)。
	// **引くのは遷移のときだけ**なので、 持っているものがあるときしか作らない。
	std::map<std::string, transition_spec> resolved_transitions;

	// id 解決テーブル (= parsed_layout.id_map のコピー)。 focus_by_id で
	// element を引くのに使う。
	std::map<std::string, std::shared_ptr<ce::element>> id_map;

	// id 付き widget の登録順リスト (id+type)。 list_widgets() 用。
	std::vector<overlay_session::widget_desc> widgets;

	// focus poll が更新する「現在 focus されている id」スロット。 ホストが
	// focused_id() で読む。
	std::shared_ptr<std::string> focused_id_slot;

	// hover (マウスオーバー) 追従の poll + 現在 hover id スロット。 hover トリガ演出用。
	std::function<void()> hover_poll;
	std::shared_ptr<std::string> hovered_id_slot;

	// focus トリガ演出を有効にするか (JSON "input":{"focus_anim":false})。 hover_focus
	// 併用時の focus×hover 多重発火を避ける逃がし。
	bool focus_anim = true;

	// i18n: 言語切替 closure (StringStore を捕捉)。 set_language() から呼ぶ。
	// "strings" 未定義でも parsed_layout から非 null で渡る (no-op)。
	// 戻り値 = 言語が実際に変わったか (ダーティ判定用)。
	std::function<bool(const std::string&)> set_language_fn;

	// 変数書込 closure (VariableStore を捕捉)。 set_var() から呼ぶ。
	// 戻り値 = 値が実際に変わったか (同値書込は false、 ダーティ判定用)。
	std::function<bool(const std::string&, const std::string&)> set_var_fn;

	// 変数の観測 (検証ツール向け)。 現在値のスナップショット、 変化通知の
	// 設置口、 JSON から集めた参照表、 画面が持つ言語の一覧。
	std::function<std::map<std::string, std::string>()> var_snapshot_fn;
	std::function<void(std::function<void(const std::string&,
	                                     const std::string&)>)> set_var_watcher_fn;
	var_ref_map var_refs;
	std::function<std::vector<std::string>()> languages_fn;

	// 読み上げ (docs/accessibility.md §4): 画面の名前 / 入場時の読み上げ文
	// (JSON top-level "a11y") と、 ホストが差した sink (start 前でもよい)。
	std::function<std::string()> a11y_title_fn;
	std::function<std::string()> a11y_announce_fn;
	std::shared_ptr<ce::a11y::sink> a11y_sink;

	// 現在の表示言語。 JSON "lang" の初期値 or set_language() で更新。
	std::string current_lang;

	// パーツ演出 (Phase A): "animate" 由来の変換アニメ。 start() で初期化し、
	// render_to_buffer で経過 ms 分 tick する。 空なら一切のコスト無し。
	animator anim;
	std::uint64_t last_anim_ms = 0;

	// named-action 入力バインド (組込デフォルト ⊕ input_defaults.jsonc ⊕
	// 画面別 "input"."bindings" のマージ結果)。 key/pad は view の shortcut
	// 機構に登録済みなのでここには持たない。 mouse/wheel はセッションが
	// on_mouse_down / on_mouse_wheel で直接ディスパッチする。
	std::map<int, std::string> mouse_actions;   // ce::mouse_button::what → action
	std::map<int, std::string> wheel_actions;   // +1(up) / -1(down) → action

	// SE マップ (マージ済)。 action 名 or カテゴリ → SE 名。 発火は
	// external_cb("<se>", false, SE名) でホスト通知 (ホストが kag.se 等で鳴らす)。
	std::map<std::string, std::string> se_map;

	// nav SE 用: focus 変化検出 (キーボード/dpad/stick/hover どの経路でも
	// focused_id_slot の変化として一元的に拾える)。
	std::string se_last_focused;
	bool se_focus_seen = false;
	// ホストが focus_by_id で動かしたフォーカスは nav SE を鳴らさない
	// (画面を開いた直後に TJS 等がフォーカスを置き直すたびに鳴ってしまうため)。
	// 次の update で変化を見たら落とす。
	bool se_quiet_focus = false;
	// マウスでの再入 SE 用: フォーカス中の部品 (se_ptr_focus_id) の矩形に
	// ポインタが入っているか。 フォーカスが変わったら update で取り直し、
	// ポインタが外から入り直したら (フォーカスは変わらなくても) nav を鳴らす。
	std::string se_ptr_focus_id;
	bool se_ptr_in_focus = false;
	// フォーカスが初めて確定したか。 開いた直後の 1 フレーム目は
	// focused_id_slot がまだ空で、 確定は次フレームに起きる。
	bool focus_ever_seen = false;

	// --- 再ラスタライズ抑止 (ダーティ管理) ---
	// needs_render_: 次の render_to_buffer が必要か。 入力転送 / focus・hover
	// 変化 / 演出 tick / view 内部の refresh 要求 (キャレット点滅等) /
	// set_var・set_language の実変化で立ち、 render_to_buffer の成功で下りる。
	// 初回は必ず描く。
	bool needs_render_ = true;
	// --- 部分再描画用のダーティ領域 (render_to_buffer_partial) ---
	// dirty_full_: 全面再描画が必要 (初回 / 入力・focus・演出・set_var 等、
	// 位置を特定できない契機)。 false の間は dirty_px_* が合併ダーティ矩形
	// (直近 draw の密度における buffer ピクセル座標)。 view の refresh(rect)
	// は **view 論理 px** で届く (canvas::user_to_device は初期行列 = 描画
	// 密度を畳まない相対変換のため) ので、 合併時に直近 render の密度で
	// buffer px へ直す。
	// needs_render_ を立てる契機のうち rect を特定できるのは view の
	// refresh(rect) 経由のみで、 それ以外は update() 冒頭の昇格処理で
	// 全面扱いになる (契機側のコードは無変更で正しさを保つ)。
	bool dirty_full_ = true;
	float dirty_px_l_ = 0, dirty_px_t_ = 0, dirty_px_r_ = 0, dirty_px_b_ = 0;
	// 直近 render の buffer サイズ。 密度が変わったら蓄積 px 矩形は無効。
	int last_buf_w_ = 0, last_buf_h_ = 0;
	// 描画命令の受け口 (set_render_sink)。null なら画素バッファへ描く
	ce::render_sink* sink_ = nullptr;
	void mark_dirty_rect_px(float l, float t, float r, float b)
	{
		needs_render_ = true;
		if (dirty_full_) return;   // 既に全面なら矩形は無意味
		if (dirty_px_r_ <= dirty_px_l_ || dirty_px_b_ <= dirty_px_t_) {
			dirty_px_l_ = l; dirty_px_t_ = t; dirty_px_r_ = r; dirty_px_b_ = b;
		} else {
			if (l < dirty_px_l_) dirty_px_l_ = l;
			if (t < dirty_px_t_) dirty_px_t_ = t;
			if (r > dirty_px_r_) dirty_px_r_ = r;
			if (b > dirty_px_b_) dirty_px_b_ = b;
		}
	}
	void clear_dirty()
	{
		dirty_full_ = false;
		dirty_px_l_ = dirty_px_t_ = dirty_px_r_ = dirty_px_b_ = 0;
	}
	// 変数変化の通知 (set_var_change_notifier) が来た回数。 1 件も来なければ
	// 変化した要素を特定できていない = 全面再描画へフォールバックする。
	int var_change_hits = 0;

	// 演出中の要素が「今の変換で」占める矩形を集める (user 座標)。
	// proxy が描画時に控えた subject 矩形から算術で求めるだけなので、
	// 要素ツリーの走査は起きない。 同じ xform_state を共有する束縛
	// (move+scale の同時掛け等) は 1 つにまとめる。
	// @return 全ての active 束縛で矩形を出せたか (false なら呼出側は全面へ)
	bool collect_anim_rects(std::vector<ce::rect>& out)
	{
		bool all_resolved = true;
		const xform_state* seen[16];
		int nseen = 0;
		for (const auto& b : anim.bindings()) {
			// active に加えて「この tick で完了した」束縛も拾う。 完了 tick にも
			// 最終位置への移動があり、 active だけ見ると最終矩形が漏れて
			// 演出付き要素がそのフレームだけ欠ける (次の全面描画まで残留)。
			if ((!b.active && !b.finished_tick) || !b.st) continue;
			bool dup = false;
			for (int i = 0; i < nseen; ++i)
				if (seen[i] == b.st.get()) { dup = true; break; }
			if (dup) continue;
			if (nseen < 16) seen[nseen++] = b.st.get();
			ce::rect r{};
			if (!transformed_bounds(*b.st, r)) { all_resolved = false; continue; }
			out.push_back(r);
		}
		return all_resolved;
	}
	// user 座標の矩形群を、 直近 render の密度で buffer px に直して積む。
	void mark_rects_px(const std::vector<ce::rect>& rects)
	{
		const float d = (view_w > 0 && last_buf_w_ > 0)
			? static_cast<float>(last_buf_w_) / view_w : 1.0f;
		const float m = 2.0f;   // AA / 端数の吸収
		for (const auto& r : rects) {
			mark_dirty_rect_px((r.left - m) * d, (r.top - m) * d,
			                   (r.right + m) * d, (r.bottom + m) * d);
		}
	}

	// id 指定でその要素の矩形をダーティにする。 空 id は「対象なし」として
	// 成功扱い (focus が外れて何処にも無い状態は塗り直す対象が無い)。
	// 未知の id は false → 呼出側が全面へフォールバックする。
	bool mark_id_dirty(const std::string& id)
	{
		if (id.empty()) return true;
		auto it = id_map.find(id);
		if (it == id_map.end() || !it->second) return false;
		return mark_element_dirty(*it->second);
	}


	// 「この要素の見た目が変わった」をダーティ矩形にする。
	// ⚠ 要素は自分の bounds を**はみ出して描く**ことがある (レイアウトを
	//    再計算しないまま label の text が伸びた場合など)。 bounds ちょうどを
	//    ダーティにすると、 はみ出した部分の前フレームが消え残る。 そこで
	//    要素の自然サイズ (limits().min) が bounds を超えていれば、 その差分を
	//    左右/上下対称に足して覆う (どちら寄せで描かれるか分からないため)。
	//    変更前の見た目 (伸びていた頃) も覆う必要があるので、 呼出側は
	//    「変更前」と「変更後」の 2 回呼ぶ (合併されて両方を含む矩形になる)。
	// 座標は view の user 座標なので、 直近 render の密度で buffer px へ直す。
	bool mark_element_dirty(ce::element& e)
	{
		if (!view) return false;
		ce::rect b{};
		ce::extent nat{0, 0};
		if (!view->element_bounds(e, b, nat)) return false;
		const float d = (view_w > 0 && last_buf_w_ > 0)
			? static_cast<float>(last_buf_w_) / view_w : 1.0f;
		const float w = b.right - b.left;
		const float h = b.bottom - b.top;
		const float ex = nat.x > w ? (nat.x - w) : 0.0f;   // 横のはみ出し
		const float ey = nat.y > h ? (nat.y - h) : 0.0f;   // 縦のはみ出し
		const float m = 2.0f;   // AA / 端数の吸収
		mark_dirty_rect_px((b.left  - ex - m) * d, (b.top    - ey - m) * d,
		                   (b.right + ex + m) * d, (b.bottom + ey + m) * d);
		return true;
	}
	// canvas 子が "at_var" で動いたときのダーティ。 «移動前» と «移動後» の
	// 両方を積む — 移動後だけだと元の位置の絵が消え残り、 移動前だけだと
	// 移動先が描かれない。 引数の rect は canvas ローカル座標なので、
	// canvas の bounds を足して view 座標へ直してから px へ換算する。
	// canvas の bounds が引けない (まだ layout されていない等) ときは全面へ。
	void mark_child_rect_dirty(ce::element& canvas, ce::rect prev, ce::rect now)
	{
		needs_render_ = true;
		// 範囲が特定できたので set_var 側の «全面フォールバック» を抑える。
		var_change_hits++;
		ce::rect b{};
		ce::extent nat{0, 0};
		if (!view || !view->element_bounds(canvas, b, nat)) {
			dirty_full_ = true;
			return;
		}
		const float d = (view_w > 0 && last_buf_w_ > 0)
			? static_cast<float>(last_buf_w_) / view_w : 1.0f;
		const float m = 2.0f;   // AA / 端数の吸収
		auto mark = [&](const ce::rect& r) {
			mark_dirty_rect_px((b.left + r.left  - m) * d,
			                   (b.top  + r.top   - m) * d,
			                   (b.left + r.right + m) * d,
			                   (b.top  + r.bottom + m) * d);
		};
		mark(prev);
		mark(now);
	}

	// update() 済みで render_to_buffer 未消費か。 render_to_buffer 内での
	// 二重 update 防止 (update を呼ばない従来ホストの後方互換用)。
	bool updated_ = false;
	// ダーティ判定用の focus/hover 前回値。 SE 用 se_last_focused とは別管理
	// (SE 側は「初観測では鳴らさない」等の意味を持つため共用しない)。
	std::string dirty_last_focused;
	std::string dirty_last_hovered;

	// cursor-warp ナビ: "input":{"cursor_warp":true} で有効。 直近のナビ入力
	// 種別を追跡し、 キー/パッド由来のフォーカス変化を検出したら hot point
	// (surface 座標) をワンショットで積む。 ホストが take_key_focus_move で
	// 消費し、 実マウスカーソルを warp する。
	// ホストが与える軸リピート既定 (start 前に set_axis_repeat_default)。
	// 0 以下は「指定なし」。 画面 JSON の指定があればそちらが優先される。
	int  axis_repeat_delay_default = 0;
	int  axis_repeat_rate_default  = -1;   // -1 = 未指定 (0 は「magnitude 連動」の意味)

	bool cursor_warp_enabled = false;
	enum class nav_source { none, key, mouse };
	nav_source last_nav_source = nav_source::none;
	// on_pad_button で押下を消費したボタン (bit = pad_button の値)。 離しの
	// 消費判定を押下に揃えるために使う。
	std::uint32_t pad_taken = 0;
	bool  warp_pending = false;
	float warp_sx = 0.0f;
	float warp_sy = 0.0f;
	// 直近に要求した warp の着地点 (view 座標)。 診断ログ専用。
	//
	// かつてはここへ届く «合成 mouse move» を着地点との距離で実マウスと区別して
	// いたが、 ホストが OS の実カーソルを動かさず «仮想カーソル位置» を更新する
	// 形になったので、 そもそも折返しが来ない = 判定自体が不要になった。
	ce::point warp_target{};
	void note_warp(ce::point hp, float sx, float sy)
	{
		if (em_nav_log()) {
			em_navlogf("  note_warp view=(%.1f,%.1f) surface=(%.1f,%.1f) rect=(%.1f,%.1f)"
			           " prev_pending=%d prev_target=(%.1f,%.1f) focus=%s",
			           hp.x, hp.y, sx, sy, (float)last_rect.x, (float)last_rect.y,
			           warp_pending ? 1 : 0, warp_target.x, warp_target.y,
			           focused_id_slot ? focused_id_slot->c_str() : "");
			// hot point が「フォーカス要素の実際の矩形」に入っているかを見る。
			// 入っていなければ warp 先が別ボタンになり hover が横取りする。
			if (view && focused_id_slot) {
				auto it = id_map.find(*focused_id_slot);
				if (it != id_map.end() && it->second) {
					ce::rect b{}; ce::extent nat{0, 0};
					if (view->element_bounds(*it->second, b, nat)) {
						const bool in = (hp.x >= b.left && hp.x <= b.right &&
						                 hp.y >= b.top  && hp.y <= b.bottom);
						em_navlogf("    hot_point %s bounds=(%.1f,%.1f)-(%.1f,%.1f) %s",
						           focused_id_slot->c_str(),
						           b.left, b.top, b.right, b.bottom,
						           in ? "IN" : "** OUT (warp 先が別要素になる) **");
					}
				}
			}
		}
		warp_sx = sx;
		warp_sy = sy;
		warp_pending = true;
		warp_target  = hp;   // 診断ログ用

		// hover をその場で warp 先へ合わせる。
		//
		// 実カーソルの移動 (ホストの SetCursorPos) が生む合成 mouse move は
		// OS を一往復するので «次フレーム» にしか届かない。 それを待つと
		// フォーカス枠は今フレームで動くのに hover のハイライトだけ 1 フレーム
		// 遅れ、 連続移動中は「1 つ前の位置に残像」に見える (実際 2 か所が
		// 光っている)。 hover は view のローカル状態なのでここで先に合わせて
		// おける。 次フレームに届く合成 move は同じ座標なので何も起こさない。
		if (view) {
			last_cursor = hp;
			view->cursor(hp, ce::cursor_tracking::hovering);
		}
	}

	// 合成キーイベントを view へ送る (press + release)。 named-action の
	// accept/nav/focus/page はネイティブキー経路の再利用としてこれで実装する。
	void send_key(ce::key_code kc, int mods = 0)
	{
		if (!view) return;
		view->key(ce::key_info{kc, ce::key_action::press, mods});
		view->key(ce::key_info{kc, ce::key_action::release, mods});
	}

	// スクロールを view へ送る。 amount は wheel ノッチ相当 (+ = 上)。
	// 位置はカーソル既知ならそこ、 未知 (パッド/キー操作のみ) なら view 中央。
	void scroll_amount(float amount)
	{
		if (!view) return;
		ce::point p = last_cursor;
		if (p.x <= 0.0f && p.y <= 0.0f) {
			p = ce::point{view_w * 0.5f, view_h * 0.5f};
		}
		view->scroll(ce::point{0.0f, amount}, p);
	}

	// SE 発火: se_map をキー名で引き external_cb へ通知。 未登録キーは無音。
	void play_se(const std::string& key)
	{
		if (!external_cb) return;
		auto it = se_map.find(key);
		if (it == se_map.end()) return;
		external_cb("<se>", false, value_t{it->second});
	}

	// action 名 → SE。 個別 action 名の登録が優先、 無ければカテゴリで引く。
	// accept はここでは鳴らさない (button click = fire() 側で一元発火。
	// pad A → enter 合成 → button activate → fire と二重になるため)。
	// nav カテゴリ (nav_* / focus_*) も鳴らさない。 これらは合成キーで
	// フォーカスを動かし、 移動はフォーカス変化の検出 (update) で nav として
	// 鳴るので、 ここでも鳴らすと二重になる (動けない端では鳴らない)。
	void play_se_for_action(const std::string& action)
	{
		if (action == "accept") return;
		if (se_map.count(action)) { play_se(action); return; }
		const char* cat = action_se_category(action);
		if (cat && std::string_view(cat) == "nav") return;
		if (cat) play_se(cat);
	}

	// 値変更 SE。 widget id の個別指定が優先、 無ければカテゴリ change。
	void play_change_se(const std::string& id)
	{
		if (se_map.count(id)) play_se(id);
		else                  play_se("change");
	}

	// nav SE (フォーカスの移動 / マウスでの再入)。 移動先 widget の個別指定
	// "nav.<id>" があればそちらを、 無ければカテゴリ nav を引く。
	void play_nav_se(const std::string& id)
	{
		const std::string key = "nav." + id;
		if (se_map.count(key)) play_se(key);
		else                   play_se("nav");
	}

	// ポインタ p が id の要素の矩形に入っているか。
	bool pointer_in_id(const std::string& id, ce::point p)
	{
		if (id.empty() || !view) return false;
		auto it = id_map.find(id);
		if (it == id_map.end() || !it->second) return false;
		ce::rect b{};
		ce::extent nat{0, 0};
		if (!view->element_bounds(*it->second, b, nat)) return false;
		return b.includes(p);
	}

	// マウスでの再入 SE。 hover_focus はポインタが同じ部品へ戻ってもフォーカスが
	// 変わらないので、 フォーカス変化の検出だけでは «一度外して戻る» で鳴らない。
	// フォーカス中の部品の矩形に外から入ったときにここで nav を鳴らす。
	// フォーカスが変わった直後 (slot と se_ptr_focus_id が食い違う間) は何も
	// しない (移動の nav は update 側で鳴り、 基準もそこで取り直す)。
	void check_pointer_reentry(ce::point p)
	{
		if (se_map.empty() || !focused_id_slot) return;
		const std::string& cur = *focused_id_slot;
		if (cur.empty() || cur != se_ptr_focus_id) return;
		const bool inside = pointer_in_id(cur, p);
		if (inside && !se_ptr_in_focus && !hover_gate) play_nav_se(cur);
		se_ptr_in_focus = inside;
	}

	// named UI action のディスパッチ本体。 key/pad は view shortcut callback
	// から (fire_shortcut の遅延タスク内)、 mouse/wheel は on_mouse_* から
	// 直接呼ばれる。 組込 action 以外はホストへ通知する (quick action 枠:
	// 例 {"pad":"start","action":"open_menu"} → onAction("<action>", "open_menu"))。
	void dispatch_action(const std::string& action)
	{
		if (action.empty() || action == "none") return;
		play_se_for_action(action);
		if (action == "cancel")           { begin_finish("");                  return; }
		if (action == "accept")           { send_key(ce::key_code::enter);     return; }
		if (action == "nav_up")           { send_key(ce::key_code::up);        return; }
		if (action == "nav_down")         { send_key(ce::key_code::down);      return; }
		if (action == "nav_left")         { send_key(ce::key_code::left);      return; }
		if (action == "nav_right")        { send_key(ce::key_code::right);     return; }
		if (action == "focus_next")       { send_key(ce::key_code::tab);       return; }
		if (action == "focus_prev")       { send_key(ce::key_code::tab, ce::mod_shift); return; }
		if (action == "page_prev")        { send_key(ce::key_code::page_up);   return; }
		if (action == "page_next")        { send_key(ce::key_code::page_down); return; }
		if (action == "scroll_up")        { scroll_amount(+1.0f); return; }
		if (action == "scroll_down")      { scroll_amount(-1.0f); return; }
		if (action == "scroll_page_up")   { scroll_amount(+8.0f); return; }
		if (action == "scroll_page_down") { scroll_amount(-8.0f); return; }
		if (external_cb) external_cb("<action>", false, value_t{action});
	}

	// 3層マージ済みのバインド列を適用する。 key/pad は view の shortcut 機構へ
	// (repeat / force / 優先順位を既存機構と共有)、 mouse/wheel は impl の
	// マップへ。 後勝ちマージは layers の順序で表現する。
	// この適用は apply_input (画面別 legacy "shortcuts" / tab_view の登録) より
	// 先に行うこと — 明示宣言が同一入力の action バインドを上書きできるように。
	void apply_action_bindings(
		std::initializer_list<const std::vector<action_binding>*> layers)
	{
		// マージ (後層が同一入力を上書き)
		std::map<std::pair<int, int>, action_binding> keym;
		std::map<int, action_binding> padm;
		mouse_actions.clear();
		wheel_actions.clear();
		for (const auto* layer : layers) {
			if (!layer) continue;
			for (const auto& b : *layer) {
				switch (b.src) {
				case action_binding::source::key:
					keym[{static_cast<int>(b.key), b.mods}] = b;
					break;
				case action_binding::source::pad:
					padm[static_cast<int>(b.pad)] = b;
					break;
				case action_binding::source::mouse:
					mouse_actions[static_cast<int>(b.mbtn)] = b.action;
					break;
				case action_binding::source::wheel:
					wheel_actions[b.wheel_dir] = b.action;
					break;
				}
			}
		}

		// force 既定: cancel と none は text input focus 中も効かせる
		// (従来の ESC hard-code と同挙動)。 他は非 force (text 編集を優先し、
		// pad はキー合成へフォールスルーする)。
		auto default_force = [](const std::string& action) {
			return action == "cancel" || action == "none";
		};

		impl* p = this;
		for (auto& [kk, b] : keym) {
			ce::key_info ki{static_cast<ce::key_code>(kk.first),
			                ce::key_action::press, kk.second};
			if (b.action == "none") {
				// 入力を消費して何もしない (下層バインド/ネイティブ経路も遮断)
				view->bind_shortcut(ki, []() {}, /*force=*/true);
				continue;
			}
			if (b.action == "passthrough") {
				// 何も bind しない = このセッションでは未処理。 組込デフォルトも
				// 潰した上でホスト (ゲーム) へ素通しになる。 常駐の非モーダル
				// オーバレイで「この入力は下のゲームのもの」と宣言するのに使う
				// ("none" だと消費されてゲームに届かない)。
				continue;
			}
			if (is_identity_binding(b.action, ki.key, ki.modifiers)) {
				continue;   // ネイティブ経路がその action の実装 (再帰防止)
			}
			bool force = b.force_set ? b.force : default_force(b.action);
			std::string action = b.action;
			view->bind_shortcut(ki,
				[p, action]() { p->dispatch_action(action); }, force);
		}
		for (auto& [pk, b] : padm) {
			auto btn = static_cast<ce::pad_button>(pk);
			if (b.action == "none") {
				view->bind_shortcut(btn, []() {}, /*force=*/true);
				continue;
			}
			if (b.action == "passthrough") {
				continue;   // 上の key 側と同じ (未処理にしてゲームへ素通し)
			}
			bool force = b.force_set ? b.force : default_force(b.action);
			std::string action = b.action;
			view->bind_shortcut(btn,
				[p, action]() { p->dispatch_action(action); }, force);
		}
	}

	// SE マップの3層マージ (後勝ち)。
	void merge_se(std::initializer_list<const std::map<std::string,
	              std::string>*> layers)
	{
		se_map.clear();
		for (const auto* layer : layers) {
			if (!layer) continue;
			for (const auto& kv : *layer) se_map[kv.first] = kv.second;
		}
	}

	void fire(std::string_view id, bool is_button_click, const value_t& payload)
	{
		// widget の値変化 / click は見た目が変わる (checkbox マーク、 押下状態等)。
		// 変わるのは原則この widget 自身の矩形。 連動して変わる他 widget
		// (変数連動 label 等) は set_var 通知 / view の refresh(rect) が別途
		// 矩形ダーティを積むので、 ここは自身の分だけ積み、 id から矩形を
		// 引けないときのみ全面へフォールバックする。
		needs_render_ = true;
		if (!mark_id_dirty(std::string(id))) dirty_full_ = true;
		// 外部 callback はあらゆるイベント (state 変化 + 全 button click) に
		// 対して呼ぶ。 これで Dialog::onAction 経路で TJS 側が反応できる。
		std::string id_s(id);
		if (!is_button_click) {
			accumulated.values[id_s] = payload;
		}
		// accept SE は button click で一元発火 (マウス左click / Enter /
		// pad A→enter 合成、 どの経路でもここに集約される)。
		if (is_button_click) {
			if (se_map.count(id_s)) play_se(id_s);   // 個別 button id 指定が優先
			else                    play_se("accept");
		}
		if (external_cb) {
			external_cb(id_s, is_button_click, payload);
		}
		// 決定 (select) 演出は button click、 値変化 (change) は state widget の
		// 値変化 (is_button_click=false) で発火。
		if (!anim.empty()) {
			anim.fire(is_button_click ? anim_binding::trigger::select
			                          : anim_binding::trigger::change, id_s);
		}
		// "close_on_click": true な button click のみセッションを終了させる。
		// 含まれない button click は外部 callback の発火だけで継続。
		if (is_button_click && close_button_ids.count(id_s)) {
			begin_finish(id_s);
		}
	}

	// セッション終了を要求する。 exit 演出があれば即終了せず再生してから終了
	// する (退場×遷移の協調)。 action は結果に記録され、 遷移先決定に使われる。
	void begin_finish(std::string action)
	{
		if (finished_ || exiting_) return;   // 既に退場処理中
		accumulated.action = std::move(action);
		needs_render_ = true;   // exit 演出の初期値適用ぶん (即終了なら未使用で無害)
		dirty_full_ = true;   // 範囲不明 (全面)
		// "actions" 付きの exit 束縛は、 この終了 action が対象のときだけ再生する
		if (!anim.empty() && anim.count_exit(accumulated.action) > 0) {
			// exit 束縛を再生開始。 完了は update 側で検出して finished_ に。
			anim.fire_exit(accumulated.action);
			exiting_ = true;
			last_anim_ms = em_now_ms();
		} else {
			finished_ = true;
		}
	}

	// surface logical → view local 座標。 last_rect を引くだけ
	// (scale 倍率は不要 — surface も view local も logical)。
	ce::point to_view(float sx, float sy) const
	{
		return ce::point{ sx - static_cast<float>(last_rect.x),
		                  sy - static_cast<float>(last_rect.y) };
	}
};

//---------------------------------------------------------------------------
// 公開メソッド
//---------------------------------------------------------------------------
overlay_session::overlay_session() : _impl(std::make_unique<impl>()) {}
overlay_session::~overlay_session() = default;

bool overlay_session::start(const std::string& json_utf8,
                            int view_width, int view_height,
                            float pixel_scale,
                            event_callback external_cb,
                            const std::string& resource_base)
{
	_impl->external_cb = std::move(external_cb);

	if (_impl->started) {
		em_logf("overlay_session::start: already started");
		return false;
	}
	if (view_width <= 0 || view_height <= 0 || pixel_scale <= 0.0f) {
		em_logf("overlay_session::start: invalid view size or scale");
		return false;
	}

	// ランタイム初期化を保証 (ThorVG 入りのビルドでは ThorVG も)。
	if (!init()) return false;

	// JSON 解析 + イベント callback で値収集
	impl* p = _impl.get();
	auto layout = parse_from_string(json_utf8,
		[p](std::string_view id, bool is_btn, const value_t& v) {
			p->fire(id, is_btn, v);
		},
		resource_base, p->drag_slot, p->se_change_slot);
	*p->se_change_slot = [p](const std::string& id) { p->play_change_se(id); };

	if (!layout.root) {
		em_logf("overlay_session::start: layout parse failed");
		return false;
	}

	_impl->layout_root = layout.root;
	_impl->view_w = view_width;
	_impl->view_h = view_height;
	_impl->anchor_x = layout.anchor_x;
	_impl->anchor_y = layout.anchor_y;
	_impl->margin   = layout.margin;
	_impl->placement_base = layout.placement_base;
	_impl->scale  = pixel_scale;
	_impl->close_button_ids = layout.close_button_ids;
	_impl->focus_poll = std::move(layout.focus_poll);
	_impl->hover_poll = std::move(layout.hover_poll);
	_impl->focus_link_elements = std::move(layout.focus_link_elements);
	_impl->frame_tickers = std::move(layout.frame_tickers);
	_impl->hovered_id_slot = layout.hovered_id_slot;
	_impl->focus_anim = layout.focus_anim;
	_impl->transitions = std::move(layout.transitions);
	_impl->id_map = std::move(layout.id_map);
	for (auto& it : layout.id_types)
		_impl->widgets.push_back({ std::move(it.first), std::move(it.second) });
	_impl->focused_id_slot = layout.focused_id_slot;
	_impl->set_language_fn = std::move(layout.set_language);
	_impl->current_lang = std::move(layout.lang);
	_impl->set_var_fn = std::move(layout.set_var);
	_impl->var_snapshot_fn = std::move(layout.var_snapshot);
	_impl->set_var_watcher_fn = std::move(layout.set_var_watcher);
	_impl->var_refs = std::move(layout.var_refs);
	_impl->languages_fn = std::move(layout.languages);

	// パーツ演出束縛を animator に積み、 初期値 (進捗 0) を適用してから開始。
	for (auto& b : layout.animations) _impl->anim.add(std::move(b));
	_impl->anim.start();
	_impl->last_anim_ms = em_now_ms();

	_impl->view = std::make_unique<ce::view>(
		ce::extent{ static_cast<float>(view_width),
		            static_cast<float>(view_height) });
	_impl->view->content(ce::hold_any(_impl->layout_root));
	// ホイールは «目盛り» (1.0) で渡す (一覧・段付きスライダ等が段数として使う)。
	// 画素で動く scroller だけ、 1 目盛りの距離に直す。
	_impl->view->scroll_unit(kWheelScrollUnit);

	// 読み上げ: 画面の名前と入場時の一言、 先に差されていた sink。
	_impl->a11y_title_fn = std::move(layout.a11y_title);
	_impl->a11y_announce_fn = std::move(layout.a11y_announce);
	if (_impl->a11y_title_fn)
		_impl->view->a11y_name(_impl->a11y_title_fn());
	if (_impl->a11y_announce_fn) {
		auto text = _impl->a11y_announce_fn();
		if (!text.empty()) _impl->view->announce(std::move(text));
	}
	if (_impl->a11y_sink)
		_impl->view->a11y_sink(_impl->a11y_sink);

	// 部分再描画: 変数変化で見た目が変わった要素を、 その要素の bounds だけの
	// ダーティとして view へ登録する (全面再描画を避ける)。 view::refresh は
	// 遅延タスクなので、 同フレームの update() 内 poll() で矩形が確定する。
	// 通知が 1 件も来なかった変数書込は範囲不明 → 呼出側が全面へフォールバック。
	if (layout.set_var_change_notifier) {
		layout.set_var_change_notifier(
			[impl = _impl.get()](ce::element& e) {
				if (impl->mark_element_dirty(e)) impl->var_change_hits++;
			});
	}

	// canvas 子の配置 rect が at_var で動いたとき (位置が変わる要素は上の
	// 要素ベース通知では «移動後» を出せない) は、 移動前後の rect を
	// そのまま受け取ってダーティにする。
	if (layout.set_child_rect_notifier) {
		layout.set_child_rect_notifier(
			[impl = _impl.get()](ce::element& canvas, ce::rect prev,
			                     ce::rect now) {
				impl->mark_child_rect_dirty(canvas, prev, now);
			});
	}

	// 入力バインド3層 (後勝ち): ①組込デフォルト → ②プロジェクト共通
	// input_defaults.jsonc → ③画面別 "input"."bindings"。 view settings も
	// 同順 (②を先に適用し、 ③は下の apply_input が上書き)。
	const input_defaults_data* gdef = global_input_defaults(resource_base);
	if (gdef && gdef->apply_settings) gdef->apply_settings(*_impl->view);
	_impl->apply_action_bindings({
		&builtin_default_bindings(),
		gdef ? &gdef->actions.bindings : nullptr,
		&layout.actions.bindings });
	_impl->merge_se({
		gdef ? &gdef->actions.se : nullptr,
		&layout.actions.se });

	// cursor-warp 有効判定 (3層マージ: 組込 off → 共通 → 画面別)。
	{
		int warp = 0;
		if (gdef && gdef->actions.cursor_warp >= 0)
			warp = gdef->actions.cursor_warp;
		if (layout.actions.cursor_warp >= 0)
			warp = layout.actions.cursor_warp;
		_impl->cursor_warp_enabled = (warp == 1);
	}

	// ホストが与えた軸リピート既定 (-paddelay / -padinterval 等) を、
	// 共通 input_defaults.jsonc の後・画面別 "input" の前に当てる。
	// これで優先順は 画面 JSON > ホスト指定 > input_defaults.jsonc > 組込既定。
	if (_impl->axis_repeat_delay_default > 0
	    || _impl->axis_repeat_rate_default >= 0) {
		_impl->view->axis_repeat(
			(_impl->axis_repeat_delay_default > 0)
				? _impl->axis_repeat_delay_default
				: _impl->view->axis_repeat_delay(),
			(_impl->axis_repeat_rate_default >= 0)
				? _impl->axis_repeat_rate_default
				: _impl->view->axis_repeat_rate());
	}

	// JSON "input" ブロックの設定 (arrow_focus_nav / pad mode / bind 等) を適用。
	// id 解決に内部 element map を使うため content() 後でないと駄目。
	// legacy "shortcuts" / tab_view の登録は action バインドの後に走るので、
	// 同一入力に対する明示宣言が優先される。
	if (layout.apply_input) layout.apply_input(*_impl->view);

	// 置きっぱなしのポインタで初期フォーカスが流れないようにゲートを張る
	// (impl::hover_gate の説明を参照)。 apply_input が hover_focus の
	// JSON 設定を当てた後でないと、 元の設定を取り違える。
	if (_impl->view->hover_focus()) {
		_impl->view->hover_focus(false);
		_impl->hover_gate      = true;
		_impl->hover_gate_seen = false;
	}

	// 初期フォーカス。 指定は 2 系統ある:
	//   1. "input":{"initial_focus":"<id>"} — 画面全体の指定。 こちらが勝つ。
	//   2. 要素側の "initial_focus": true — 候補が複数あれば先頭の «有効な»
	//      ものへ。
	// 両方を «1 つの» deferred でまとめて決める。 分けて書くと、 要素側は
	// post の中でさらに view::focus() (これ自体が post) を呼ぶため 1 周遅く
	// 着地し、 id 指定を後から上書きしてしまう。
	// 次 idle まで遅らせるのは、 show 直後にホストが set_var した enabled_var
	// を反映してから有効/無効を判定するため (例: cmd_enabled を show 後に
	// 注入する画面)。
	ce::element_ptr focus_by_id;
	if (!layout.actions.initial_focus_id.empty()) {
		auto fit = _impl->id_map.find(layout.actions.initial_focus_id);
		if (fit != _impl->id_map.end()) {
			focus_by_id = fit->second;
		} else {
			em_logf("elements_modal: input.initial_focus id '%s' not found",
			        layout.actions.initial_focus_id.c_str());
		}
	}
	// start() 直後にホストが focus_by_id() を呼んだときは、 そちらを優先する
	// (initial_focus はその画面の既定。 前回の位置へ戻す等のホスト指定が勝つ)。
	_impl->host_focus_requested_ = false;
	if (focus_by_id || !layout.initial_focus_list.empty() || layout.initial_focus) {
		auto cands = layout.initial_focus_list;
		auto fb    = layout.initial_focus;
		auto* iraw = _impl.get();
		auto* vraw = _impl->view.get();
		_impl->view->post(
			[iraw, vraw, byid = std::move(focus_by_id), cands = std::move(cands),
			 fb = std::move(fb)]() {
				if (iraw->host_focus_requested_) return;
				if (byid) { vraw->focus(byid); return; }
				for (auto const& e : cands) {
					if (e && e->is_enabled()) { vraw->focus(e); return; }
				}
				if (fb) vraw->focus(fb);
			});
	}

	_impl->started          = true;
	_impl->finished_        = false;
	return true;
}

void overlay_session::close(std::string action)
{
	if (!_impl->started) return;
	_impl->begin_finish(std::move(action));   // exit 演出があれば再生してから終了
}

bool overlay_session::active() const
{
	// 退場演出の再生中 (exiting_) は入力を受け付けない。 描画 (render_to_buffer)
	// は finished_ を直接見るので exit 演出中も継続する。
	return _impl->started && !_impl->finished_ && !_impl->exiting_;
}

bool overlay_session::finished() const
{
	return _impl->started && _impl->finished_;
}

const result& overlay_session::get_result() const
{
	return _impl->accumulated;
}

const std::map<std::string, transition_spec>&
overlay_session::transitions() const
{
	// "target_var" を持つものがあれば、 **そのときの変数の値**で行き先を
	// 埋めた写しを返す。 1 つも持っていなければ素のものをそのまま返す
	// (写しを作らない)。
	bool any = false;
	for (const auto& kv : _impl->transitions) {
		if (!kv.second.target_var.empty()) { any = true; break; }
	}
	if (!any) {
		return _impl->transitions;
	}
	_impl->resolved_transitions = _impl->transitions;
	for (auto& kv : _impl->resolved_transitions) {
		if (kv.second.target_var.empty()) continue;
		std::string v;
		// **空や未設定は «指定なし»。** 書いてある target へ落とす
		if (get_var(kv.second.target_var, v) && !v.empty()) {
			kv.second.target = std::move(v);
		}
	}
	return _impl->resolved_transitions;
}

const std::string& overlay_session::focused_id() const
{
	static const std::string empty;
	if (!_impl || !_impl->focused_id_slot) return empty;
	return *_impl->focused_id_slot;
}

bool overlay_session::focus_consumes_text() const
{
	if (!_impl || !_impl->view) return false;
	return _impl->view->focus_wants_text_input();
}

bool overlay_session::last_input_is_key_nav() const
{
	return _impl && _impl->last_nav_source == impl::nav_source::key;
}

bool overlay_session::focus_text_caret(render_rect& out_caret,
                                       render_rect& out_area) const
{
	if (!_impl || !_impl->view) return false;
	cycfi::elements::rect caret, area;
	if (!_impl->view->focus_text_caret(caret, area)) return false;
	auto to_rect = [](const cycfi::elements::rect& r) {
		const int l = static_cast<int>(std::floor(r.left));
		const int t = static_cast<int>(std::floor(r.top));
		const int rr = static_cast<int>(std::ceil(r.right));
		const int b = static_cast<int>(std::ceil(r.bottom));
		return render_rect{ l, t, rr - l, b - t };
	};
	out_caret = to_rect(caret);
	out_area  = to_rect(area);
	return true;
}

void overlay_session::focus_by_id(const std::string& id)
{
	if (!_impl || !_impl->view || id.empty()) return;
	auto it = _impl->id_map.find(id);
	if (it == _impl->id_map.end()) {
		em_logf("overlay_session::focus_by_id: id '%s' not found",
		        id.c_str());
		return;
	}
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	_impl->host_focus_requested_ = true;
	_impl->se_quiet_focus = true;
	_impl->view->focus(it->second);
}

std::vector<overlay_session::widget_desc> overlay_session::list_widgets() const
{
	if (!_impl) return {};
	return _impl->widgets;
}

bool overlay_session::activate_by_id(const std::string& id)
{
	if (!_impl || !_impl->view || id.empty()) return false;
	auto it = _impl->id_map.find(id);
	if (it == _impl->id_map.end()) return false;
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	// focus は遅延タスクなので、 poll() で即時適用してから Enter を送る。
	_impl->view->focus(it->second);
	_impl->view->poll();
	bool handled = on_key_down(ce::key_code::enter, 0);
	on_key_up(ce::key_code::enter, 0);
	return handled || true;   // 既知 id へ送れた時点で成功扱い
}

namespace {

// 言語連動フォント: 現在言語をフォント層へ伝え、 置換表に fallback (既定
// families チェーンの言語別並び) が宣言されていれば theme のフォント
// ファミリを差し替える (無い言語では最初の swap 前の並びへ戻す)。
// 変化があったら true (再描画要)。 theme の _families は string_view なので
// 実体は関数ローカル static に保持する (プロセス寿命)。
bool apply_font_language(const std::string& lang)
{
	namespace ce = cycfi::elements;
	static std::string s_saved_families;    // swap 前の既定チェーン (初回捕捉)
	static std::string s_active_families;   // 現在 theme に貼っている実体
	static bool s_swapped = false;

	bool changed = (ce::get_font_language() != lang);
	ce::set_font_language(lang);

	std::string fb = ce::font_language_fallback(lang);
	if (fb.empty() && !s_swapped)
		return changed;                      // theme は触っていない
	auto thm = ce::get_theme();
	if (s_saved_families.empty())
		s_saved_families = std::string(thm.label_font._families);
	const std::string& target = fb.empty() ? s_saved_families : fb;
	if (s_active_families == target && s_swapped == !fb.empty())
		return changed;
	s_active_families = target;
	s_swapped = !fb.empty();
	std::string_view fams(s_active_families);   // static の寿命を持つ
	thm.label_font._families    = fams;
	thm.heading_font._families  = fams;
	thm.text_box_font._families = fams;
	thm.system_font._families   = fams;
	// icon_font ("elements_basic" 独自グリフ) は対象外
	ce::set_theme(thm);
	return true;
}

} // namespace

void overlay_session::set_drag_callback(drag_callback cb)
{
	if (!_impl) return;
	// スロットの «中身» を差し替える。 build 済みの widget はスロットを
	// 共有しているので、 start() 後に設定しても届く。
	*_impl->drag_slot = std::move(cb);
}

void overlay_session::set_language(const std::string& lang)
{
	if (!_impl) return;
	_impl->current_lang = lang;
	// フォント置換の現在言語 + fallback チェーンを先に反映 (置換表が無ければ
	// 実質 no-op)。 変化したら表示文字列が同じでも再描画する。
	bool font_changed = apply_font_language(lang);
	// 表示文字列 (set_text 済 label) は実際に言語が変わったときだけ再発火。
	bool strings_changed =
		_impl->set_language_fn && _impl->set_language_fn(lang);
	if (font_changed || strings_changed) {
		_impl->needs_render_ = true;
		_impl->dirty_full_ = true;   // 範囲不明 (全面)
	}
	// 読み上げ: 画面の名前も訳し直す (部品の名前は読むたびに引き直される)
	if (_impl->view) {
		if (_impl->a11y_title_fn)
			_impl->view->a11y_name(_impl->a11y_title_fn());
		_impl->view->a11y_invalidate();
	}
}

//---------------------------------------------------------------------------
// 読み上げ (docs/accessibility.md §4)
//---------------------------------------------------------------------------
void overlay_session::a11y_sink(std::shared_ptr<ce::a11y::sink> s)
{
	if (!_impl) return;
	_impl->a11y_sink = s;
	if (_impl->view) _impl->view->a11y_sink(std::move(s));
}

ce::a11y::snapshot overlay_session::a11y_snapshot()
{
	if (!_impl || !_impl->view) return {};
	return _impl->view->a11y_snapshot();
}

void overlay_session::a11y_perform(ce::a11y::node_id id, ce::a11y::action act,
                                   ce::a11y::action_arg arg)
{
	if (!_impl || !_impl->view) return;
	_impl->view->a11y_perform(id, act, std::move(arg));
	// 実行は次の update() の poll。 何が変わるか分からないので全面。
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;
}

bool overlay_session::a11y_perform(const std::string& node, const std::string& action,
                                   const std::string& arg)
{
	if (!_impl || !_impl->view) return false;
	auto act = ce::a11y::action_from_name(action);
	if (!act) return false;
	auto snap = _impl->view->a11y_snapshot();
	for (auto const& n : snap.nodes) {
		if (ce::a11y::id_string(n) != node) continue;
		ce::a11y::action_arg a;
		if (!arg.empty()) {
			char* end = nullptr;
			double num = std::strtod(arg.c_str(), &end);
			if (end && *end == '\0') a.number = num;
			a.text = arg;
		}
		a11y_perform(n.id, *act, std::move(a));
		return true;
	}
	return false;
}

void overlay_session::announce(const std::string& text, bool assertive)
{
	if (!_impl || !_impl->view) return;
	_impl->view->announce(text,
		assertive ? ce::a11y::live::assertive : ce::a11y::live::polite);
}

std::string overlay_session::a11y_dump_json()
{
	if (!_impl || !_impl->view) return "{}";
	return ce::a11y::to_json(_impl->view->a11y_snapshot());
}

const std::string& overlay_session::language() const
{
	static const std::string empty;
	if (!_impl) return empty;
	return _impl->current_lang;
}

std::vector<std::string> overlay_session::languages() const
{
	if (!_impl || !_impl->languages_fn) return {};
	return _impl->languages_fn();
}

std::vector<overlay_session::var_desc> overlay_session::list_vars() const
{
	std::vector<var_desc> out;
	if (!_impl) return out;

	// 参照表 (JSON 由来) とストアの現在値をマージする。 どちらか片方にしか
	// 無い変数もある: 参照だけあって一度も書かれていない / 参照は無いが
	// ホストが set_var で作った。 どちらも「画面の変数」として見せる。
	std::map<std::string, std::string> values;
	if (_impl->var_snapshot_fn) values = _impl->var_snapshot_fn();

	for (const auto& kv : _impl->var_refs) {
		var_desc d;
		d.name = kv.first;
		d.used_by = kv.second;
		if (auto it = values.find(kv.first); it != values.end())
			d.value = it->second;
		out.push_back(std::move(d));
	}
	for (const auto& kv : values) {
		if (_impl->var_refs.count(kv.first)) continue;
		var_desc d;
		d.name  = kv.first;
		d.value = kv.second;
		out.push_back(std::move(d));
	}
	// 参照表もストアも std::map なので、 それぞれは名前順。 連結した全体を
	// 名前順に揃え直す (ホストがそのまま一覧に出せるように)。
	std::sort(out.begin(), out.end(),
	          [](const var_desc& a, const var_desc& b) { return a.name < b.name; });
	return out;
}

bool overlay_session::get_var(const std::string& name, std::string& out) const
{
	if (!_impl || !_impl->var_snapshot_fn) return false;
	auto values = _impl->var_snapshot_fn();
	auto it = values.find(name);
	if (it == values.end()) return false;
	out = it->second;
	return true;
}

void overlay_session::set_var_watcher(var_watcher fn)
{
	if (!_impl || !_impl->set_var_watcher_fn) return;
	_impl->set_var_watcher_fn(std::move(fn));
}

void overlay_session::set_var(const std::string& name, const std::string& value)
{
	if (!_impl) return;
	// 値が実際に変わったときだけ再描画 (同値の毎フレーム書込ではダーティに
	// しない — HUD がフレーム毎に setVar する使い方でもキャッシュが効く)。
	// 変化した要素が特定できた場合 (通知が来た場合) は view へ矩形として
	// 積まれるので、 ここで全面ダーティにはしない (部分再描画)。
	_impl->var_change_hits = 0;
	if (_impl->set_var_fn && _impl->set_var_fn(name, value)) {
		if (_impl->var_change_hits == 0) {
			// どの要素が変わったか特定できなかった → 全面
			_impl->needs_render_ = true;
			_impl->dirty_full_ = true;
		}
	}
}

void overlay_session::play_animation(const std::string& trigger,
                                     const std::string& id)
{
	if (!_impl || _impl->anim.empty()) return;
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	_impl->anim.fire(trigger_from_string(trigger), id);
}

void overlay_session::notify_view_resize(int new_view_width, int new_view_height)
{
	if (!_impl->view) return;
	if (em_nav_log()) em_logf("dirty_full: notify_view_resize %dx%d",
	                          new_view_width, new_view_height);
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	_impl->view_w = new_view_width;
	_impl->view_h = new_view_height;
	_impl->view->size(ce::extent{
		static_cast<float>(new_view_width),
		static_cast<float>(new_view_height) });
}

overlay_session::render_rect overlay_session::get_current_rect() const
{
	return _impl->last_rect;
}

//---------------------------------------------------------------------------
// 入力フォーカスを得直したときの表示合わせ (詳細は modal.h)
//---------------------------------------------------------------------------
void overlay_session::notify_input_focus_gained()
{
	if (!_impl || !_impl->view) return;
	if (!_impl->cursor_warp_enabled) return;
	ce::point hp{};
	if (!_impl->view->focused_hot_point(hp)) return;
	if (_impl->last_nav_source == impl::nav_source::key) {
		// キー/パッド操作中はカーソルを隠しているので warp してよい
		_impl->note_warp(hp, hp.x + _impl->last_rect.x, hp.y + _impl->last_rect.y);
	} else {
		// マウス操作中はカーソルを動かさず hover だけ合わせる
		_impl->last_cursor = hp;
		_impl->view->cursor(hp, ce::cursor_tracking::hovering);
		_impl->needs_render_ = true;
		_impl->dirty_full_ = true;
	}
}

bool overlay_session::take_key_focus_move(float& out_surface_x,
                                          float& out_surface_y)
{
	if (!_impl || !_impl->warp_pending) return false;
	_impl->warp_pending = false;
	out_surface_x = _impl->warp_sx;
	out_surface_y = _impl->warp_sy;
	em_navlogf("  take_warp surface=(%.1f,%.1f)", _impl->warp_sx, _impl->warp_sy);
	return true;
}

bool overlay_session::measure_content(int& out_w, int& out_h) const
{
	out_w = 0;
	out_h = 0;
	if (!_impl->view) return false;
	// run_modal と同じく view limits の min (= content の自然最小サイズ) を
	// 返す。 background が付いた layout でも box の min は ~0 なので、 layer の
	// min はそのまま content の自然サイズになる (max は box が無限大に伸ばすため
	// 使えない)。
	auto vlim = _impl->view->limits();
	out_w = static_cast<int>(vlim.min.x + 0.5f);
	out_h = static_cast<int>(vlim.min.y + 0.5f);
	return true;
}

void overlay_session::placement(float& out_anchor_x, float& out_anchor_y,
                                int& out_margin) const
{
	out_anchor_x = _impl->anchor_x;
	out_anchor_y = _impl->anchor_y;
	out_margin   = _impl->margin;
}

overlay_base overlay_session::placement_base() const
{
	return _impl->placement_base;
}

//---------------------------------------------------------------------------
// update — render_to_buffer から分離した毎フレームの状態更新。
// 「描画をスキップするフレームでも止めてはいけない」処理の集合:
//   変数/hover poll、 focus・hover 変化検出 (nav SE + cursor-warp)、
//   パーツ演出 tick、 退場演出の完了検出、 view の遅延タスク実行 (poll)。
// あわせて再描画要否 (needs_render_) を蓄積する。 ホストが毎フレーム呼び、
// false のフレームは render_to_buffer を省略して前回描画結果を提示してよい。
// 呼ばれずに render_to_buffer が呼ばれた場合は、 そちらが内部で自動実行する
// (後方互換 — 従来ホストは無変更で従来どおり動く)。
//---------------------------------------------------------------------------
bool overlay_session::update()
{
	if (!_impl->view || !_impl->started || _impl->finished_) return false;

	// elements 本体側のナビ診断ログを em の nav ログに合わせて差す/外す。
	if (em_nav_log() != ce::view::nav_log_enabled()) {
		ce::view::nav_log_sink(em_nav_log()
			? +[](const char* line) { em_navlogf("%s", line); }
			: nullptr);
	}

	// focus poll: 変数連動 label の text を更新する (focus 変化時のみ書込。
	// 実際に値が変わった label の見た目変化は下の focus 変化ダーティで拾う)。

	// ★ 先に view の遅延タスク (focus 適用) を消化してから focus を採取する。
	//
	//   view::focus() は «post» なので、 hover / ナビによるフォーカス移動は
	//   この poll で初めて実要素に反映される。 これを後回しにすると、 下の
	//   focus 変化検出と focused_hot_point() が «1 手前のフォーカス» を見て
	//   cursor-warp を出してしまう。 warp 先には 1 手前の要素があるので
	//   hover がそこへフォーカスを戻し、 次フレームは逆側へ… と 2 状態が
	//   毎フレーム入れ替わり続ける (カーソルが 2 つ見えて画面内を
	//   往復し続ける)。 ここで先に適用しておけば、 warp 先 = いまのフォーカス
	//   になり hover は同じ要素を指すので収束する。
	_impl->view->poll();

	if (_impl->focus_poll) _impl->focus_poll();
	if (_impl->hover_poll) _impl->hover_poll();


	// focus / hover の変化 → 再描画 (フォーカス枠 / hilite が変わる)。
	// SE 用 se_last_focused とは別に初観測も含めて追跡する。
	// 変化した id は新旧 2 つとも分かるので、 id_map から要素を引いて
	// **両方の矩形**をダーティにする (どちらか片方だと枠/hilite が消え残る)。
	// id 無しの要素へ移った場合など引けなければ全面へフォールバック。
	if (_impl->focused_id_slot &&
	    *_impl->focused_id_slot != _impl->dirty_last_focused) {
		const bool ok = _impl->mark_id_dirty(_impl->dirty_last_focused)
		              & _impl->mark_id_dirty(*_impl->focused_id_slot);
		_impl->dirty_last_focused = *_impl->focused_id_slot;
		_impl->needs_render_ = true;
		if (!ok) _impl->dirty_full_ = true;
		// focus_link 装飾 (行下地・行ラベル等) はフォーカス変化で
		// hilite⇔normal が切り替わるが、 フォーカス要素本体とは別要素なので
		// 上の 2 矩形では覆えない。 数は画面あたり高々十数個 + フォーカス
		// 変化時のみなので、 まとめて全部ダーティにする。
		for (auto& w : _impl->focus_link_elements) {
			if (auto p = w.lock()) {
				if (!_impl->mark_element_dirty(*p)) _impl->dirty_full_ = true;
			}
		}
	}
	if (_impl->hovered_id_slot &&
	    *_impl->hovered_id_slot != _impl->dirty_last_hovered) {
		const bool ok = _impl->mark_id_dirty(_impl->dirty_last_hovered)
		              & _impl->mark_id_dirty(*_impl->hovered_id_slot);
		_impl->dirty_last_hovered = *_impl->hovered_id_slot;
		_impl->needs_render_ = true;
		if (!ok) _impl->dirty_full_ = true;
	}

	// focus 変化検出 (nav SE + cursor-warp 共用)。 キーボード/dpad/stick/
	// hover どの経路のフォーカス移動も focused_id_slot の変化として一元的に
	// 拾える (id 付き widget が対象)。 初期フォーカス (未観測→初observe) では
	// 発火しない。
	if ((_impl->cursor_warp_enabled || !_impl->se_map.empty())
	    && _impl->focused_id_slot) {
		const std::string& cur = *_impl->focused_id_slot;

		// 初期フォーカスの hover。
		//
		// hover の見た目は実マウスカーソルの位置で決まるので、 画面を開いた
		// 直後は初期フォーカス項目がオーバー表示にならず「どこにもフォーカスが
		// 無い」ように見える (カーソルはまだ前の位置にある)。
		// warp でカーソルを動かすと、 マウス操作中のユーザのカーソルを勝手に
		// 飛ばしてしまうため、 **カーソルは動かさず「そこにマウスが乗っている
		// ことにする」** hover だけを合成する。 次に実際にマウスが動けば
		// on_mouse_move が普通に上書きするので、 マウス操作の邪魔にならない。
		if (_impl->cursor_warp_enabled && !_impl->focus_ever_seen && !cur.empty()) {
			ce::point hp{};
			if (_impl->view->focused_hot_point(hp)) {
				_impl->last_cursor = hp;
				_impl->view->cursor(hp, ce::cursor_tracking::hovering);
				_impl->needs_render_ = true;
				_impl->dirty_full_ = true;   // 範囲不明 (全面)
			}
		}
		if (!cur.empty()) _impl->focus_ever_seen = true;

		if (em_nav_log() && _impl->se_focus_seen && cur != _impl->se_last_focused)
			em_navlogf("  focus %s -> %s (src=%s warp=%s)",
			           _impl->se_last_focused.c_str(), cur.c_str(),
			           _impl->last_nav_source == impl::nav_source::key ? "key"
			             : (_impl->last_nav_source == impl::nav_source::mouse ? "mouse" : "none"),
			           (_impl->cursor_warp_enabled
			            && _impl->last_nav_source == impl::nav_source::key)
			             ? "post" : "skip");
		if (_impl->se_focus_seen && cur != _impl->se_last_focused
		    && !cur.empty()) {
			// フォーカス無し → 最初の部品 (画面を開いた直後に初期フォーカスが
			// 1 フレーム遅れて付くとき等) は移動ではないので鳴らさない
			if (!_impl->se_quiet_focus && !_impl->se_last_focused.empty())
				_impl->play_nav_se(cur);
			// キー/パッド由来の移動のみ warp イベントを積む (hover_focus に
			// よるマウス由来の移動で warp するとカーソルと喧嘩する)。
			if (_impl->cursor_warp_enabled
			    && _impl->last_nav_source == impl::nav_source::key) {
				ce::point hp{};
				if (_impl->view->focused_hot_point(hp)) {
					// view-local → surface logical (直近の描画矩形基準)
					_impl->note_warp(hp, hp.x + _impl->last_rect.x, hp.y + _impl->last_rect.y);
				}
			}
		}
		if (cur != _impl->se_ptr_focus_id) {
			_impl->se_ptr_focus_id = cur;
			_impl->se_ptr_in_focus = _impl->pointer_in_id(cur, _impl->last_cursor);
		}
		_impl->se_last_focused = cur;
		_impl->se_focus_seen = true;
		_impl->se_quiet_focus = false;
	}

	// focus / hover 変化を演出へ通知 (取得で前進、 喪失で復帰再生)。 poll の後に呼ぶ。
	// focus_anim=false なら focus トリガは止める (hover_focus 併用時の多重発火回避)。
	if (!_impl->anim.empty()) {
		if (_impl->focus_anim && _impl->focused_id_slot)
			_impl->anim.notify_focus(*_impl->focused_id_slot);
		if (_impl->hovered_id_slot)
			_impl->anim.notify_hover(*_impl->hovered_id_slot);
	}

	// パーツ演出を経過 ms 分進める (xform_state を書き換え → 次の draw に反映)。
	if (!_impl->anim.empty()) {
		const std::uint64_t now = em_now_ms();
		const float dt = (now > _impl->last_anim_ms)
		               ? static_cast<float>(now - _impl->last_anim_ms) : 0.0f;
		_impl->last_anim_ms = now;
		// 演出の部分再描画: active な束縛の変換状態から「今の見た目の矩形」を
		// tick の前後で求め、 両方をダーティにする (動いた元の場所も塗り直す
		// 必要があるため)。 矩形は proxy が描画時に控えた subject 矩形
		// (xform_state::b*) と変換量だけで算出できるので、 要素ツリーの走査は
		// 不要 = 毎フレーム回しても安い。 まだ一度も描かれていない束縛が
		// あれば矩形を出せないので全面へフォールバックする。
		std::vector<ce::rect> pre;
		const bool pre_ok = _impl->collect_anim_rects(pre);
		if (_impl->anim.tick(dt)) {
			_impl->needs_render_ = true;   // active 束縛が xform を書き換えた
			std::vector<ce::rect> post;
			const bool post_ok = _impl->collect_anim_rects(post);
			if (pre_ok && post_ok) {
				_impl->mark_rects_px(pre);
				_impl->mark_rects_px(post);
			} else {
				if (em_nav_log()) em_logf("dirty_full: anim rect 不明");
				_impl->dirty_full_ = true;
			}
		}

		// 退場演出の完了を検出して終了確定 (退場×遷移の協調)。 exit 束縛だけを
		// 見るので、 enter の無限ループ等があっても正しく完了判定できる。
		if (_impl->exiting_ &&
		    !_impl->anim.active_any(anim_binding::trigger::exit)) {
			_impl->exiting_ = false;
			_impl->finished_ = true;
		}
	}

	// 毎フレーム状態を進める要素 (スクロールの送り / 慣性)。 見た目が変わった
	// 要素は tick の中で view.refresh(要素) を出すので、 下の回収で拾われる。
	if (!_impl->frame_tickers.empty()) {
		const std::uint64_t now = em_now_ms();
		for (auto& w : _impl->frame_tickers)
			if (auto t = w.lock()) t->tick(*_impl->view, now);
	}

	// 遅延タスク (focus 適用 / キャレット点滅タイマ / shortcut 発火 等) を実行
	// してから、 view 側に蓄積された再描画要求 (refresh()) を回収する。
	// rect 付き要求 (キャレット点滅等) の座標は view 論理 px で届く
	// (canvas::user_to_device は初期行列 = 描画密度を畳まない Cairo 流儀の
	// 「相対 device」なので、 追加変換が無いトップレベルでは論理 px のまま)。
	// 直近 render の密度で buffer px へ直して合併する。 全面要求 (引数なし
	// refresh) は全面ダーティにする。
	_impl->view->poll();
	{
		bool full = false;
		ce::rect area{};
		if (_impl->view->take_refresh_request(full, area)) {
			if (full) {
				if (em_nav_log()) em_logf("dirty_full: view refresh (全面要求)");
				_impl->needs_render_ = true;
				_impl->dirty_full_ = true;
			} else {
				const float d = (_impl->view_w > 0 && _impl->last_buf_w_ > 0)
					? static_cast<float>(_impl->last_buf_w_) / _impl->view_w
					: 1.0f;
				_impl->mark_dirty_rect_px(area.left * d, area.top * d,
				                          area.right * d, area.bottom * d);
			}
		}
	}

	_impl->updated_ = true;
	return _impl->needs_render_;
}

bool overlay_session::needs_render() const
{
	return _impl->needs_render_;
}

void overlay_session::invalidate()
{
	if (em_nav_log()) em_logf("dirty_full: invalidate()");
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
}

void overlay_session::set_axis_repeat_default(int delay_ms, int rate_ms)
{
	if (!_impl) return;
	_impl->axis_repeat_delay_default = delay_ms;
	_impl->axis_repeat_rate_default  = rate_ms;
}

void overlay_session::set_pad_nav_active(bool on)
{
	if (_impl->view) _impl->view->suspend_pad_nav(!on);
}

bool overlay_session::render_to_buffer(std::uint32_t* pixel_buffer,
                                       int buffer_w_px, int buffer_h_px,
                                       int surface_w, int surface_h,
                                       render_rect& out_rect)
{
	render_rect updated{};
	return render_to_buffer_impl(pixel_buffer, buffer_w_px, buffer_h_px,
	                             surface_w, surface_h, out_rect,
	                             /*allow_partial=*/false, updated);
}

bool overlay_session::render_to_buffer_partial(std::uint32_t* pixel_buffer,
                                               int buffer_w_px, int buffer_h_px,
                                               int surface_w, int surface_h,
                                               render_rect& out_rect,
                                               render_rect& out_updated_px)
{
	return render_to_buffer_impl(pixel_buffer, buffer_w_px, buffer_h_px,
	                             surface_w, surface_h, out_rect,
	                             /*allow_partial=*/true, out_updated_px);
}

void overlay_session::set_render_sink(ce::render_sink* sink)
{
	_impl->sink_ = sink;
}

bool overlay_session::render_to_buffer_impl(std::uint32_t* pixel_buffer,
                                            int buffer_w_px, int buffer_h_px,
                                            int surface_w, int surface_h,
                                            render_rect& out_rect,
                                            bool allow_partial,
                                            render_rect& out_updated_px)
{
	out_rect = {};
	out_updated_px = {};
	if (!_impl->view || !(pixel_buffer || _impl->sink_) || buffer_w_px <= 0 || buffer_h_px <= 0) {
		return false;
	}
	if (_impl->finished_) return false;

	// このフレームでまだ update() が呼ばれていなければ実行する (update を
	// 呼ばない従来ホストの後方互換)。 update 内で finished_ になり得る
	// (退場演出の完了) ので、 その場合は従来どおり描画せず false を返す。
	if (!_impl->updated_) {
		update();
		if (_impl->finished_) return false;
	}
	_impl->updated_ = false;

	// 部分再描画の成立条件: ホストが許可 (staging に前回描画が残っている) +
	// 全面ダーティでない + 有効な蓄積矩形 + buffer サイズが前回と同じ
	// (= 蓄積 px 矩形を記録した時と密度が一致)。
	bool partial = allow_partial && !_impl->dirty_full_
	            && _impl->dirty_px_r_ > _impl->dirty_px_l_
	            && _impl->dirty_px_b_ > _impl->dirty_px_t_
	            && _impl->last_buf_w_ == buffer_w_px
	            && _impl->last_buf_h_ == buffer_h_px;

	int cl = 0, ct = 0, cr = buffer_w_px, cb = buffer_h_px;
	if (partial) {
		// 外側へ 1px 膨らませて整数境界へ (丸め落ち対策)、 buffer にクランプ
		cl = static_cast<int>(std::floor(_impl->dirty_px_l_)) - 1;
		ct = static_cast<int>(std::floor(_impl->dirty_px_t_)) - 1;
		cr = static_cast<int>(std::ceil(_impl->dirty_px_r_)) + 1;
		cb = static_cast<int>(std::ceil(_impl->dirty_px_b_)) + 1;
		if (cl < 0) cl = 0;
		if (ct < 0) ct = 0;
		if (cr > buffer_w_px) cr = buffer_w_px;
		if (cb > buffer_h_px) cb = buffer_h_px;
		if (cl >= cr || ct >= cb) {
			partial = false;   // 画面外へ流れた矩形 → 全面へフォールバック
		} else if (static_cast<long long>(cr - cl) * (cb - ct) * 4
		           >= static_cast<long long>(buffer_w_px) * buffer_h_px * 3) {
			// 3/4 以上が対象ならクリップのオーバーヘッドの方が高くつく
			partial = false;
		}
	}
	if (!partial) {
		cl = 0; ct = 0; cr = buffer_w_px; cb = buffer_h_px;
	}

	{
		// 描画密度は「呼出側が確保した buffer サイズ ÷ view logical サイズ」から
		// 毎回導出する (start() の pixel_scale 固定でなく)。 呼出側は buffer を
		// 最終 present サイズで確保すればその密度で直接ラスタライズでき、 縮小
		// present 前提の過剰レンダリングを避けられる。 従来どおり
		// view_w * pixel_scale で確保すれば従来と同じ倍率になる (後方互換)。
		const float render_scale = (_impl->view_w > 0)
			? static_cast<float>(buffer_w_px) / _impl->view_w
			: _impl->scale;
		ce::canvas cnv{ pixel_buffer,
		                static_cast<std::uint32_t>(buffer_w_px),
		                static_cast<std::uint32_t>(buffer_h_px),
		                render_scale };
		if (_impl->sink_)
			cnv.set_render_sink(_impl->sink_);
		// 描く範囲をゼロクリア (部分再描画ならダーティ矩形内だけ。他は前回描画のまま
		// = クリップ外は不変)。CPU で直接塗るモードでは最初の描画まで遅らせ、背景の
		// 矩形と 1 回の書き込みにまとめる (それ以外ではその場でクリア)
		cnv.defer_clear(cl, ct, cr, cb);
		if (partial) {
			// (1) ラスタ範囲そのものを矩形へ狭める (canvas::viewport)。
			//     canvas::clip() と違いシェイプ毎の clip 図形生成が要らない。
			//     クリア矩形と同一領域なので「クリア → 範囲内だけ再描画」が
			//     矩形内で完結し、 半透明背景でも二重合成にならない。
			cnv.viewport(cl, ct, cr - cl, cb - ct);
			// (2) view の描画対象領域も矩形にする。 composite / layer の子
			//     カリング (view_bounds との交差判定) がこれを見るので、
			//     矩形外の要素は shape 生成ごとスキップされる — ラスタだけ
			//     狭めるより効く (コストの大半は shape 生成側)。
			//     ⚠ 座標は view 論理 px で渡す。 カリング側の device_to_user は
			//     初期行列 (= render_scale) を畳まないため、 buffer px のまま
			//     渡すと縮小描画時に矩形が論理空間で小さくなり、 ダーティ領域
			//     内にある要素まで誤カリングされて消える。
			_impl->view->draw_bounds(
				ce::rect{ cl / render_scale, ct / render_scale,
				          cr / render_scale, cb / render_scale });
		}
		if (em_nav_log()) {
			// -navlog: ラスタ 1 回ごとに「部分にできたか / できなかった理由」を出す。
			// 部分再描画が効いていない画面の切り分け用 (doc/ElementsAudit.md §2)。
			em_logf("raster partial=%d (allow=%d full=%d rect=%d bufsame=%d)"
			        " dirty_px=(%d,%d)-(%d,%d) buf=%dx%d view=%dx%d rs=%.3f",
			        partial ? 1 : 0, allow_partial ? 1 : 0,
			        _impl->dirty_full_ ? 1 : 0,
			        (_impl->dirty_px_r_ > _impl->dirty_px_l_ &&
			         _impl->dirty_px_b_ > _impl->dirty_px_t_) ? 1 : 0,
			        (_impl->last_buf_w_ == buffer_w_px &&
			         _impl->last_buf_h_ == buffer_h_px) ? 1 : 0,
			        cl, ct, cr, cb, buffer_w_px, buffer_h_px,
			        _impl->view_w, _impl->view_h, render_scale);
		}
		_impl->view->draw(cnv);
		if (partial) _impl->view->draw_bounds(ce::rect{});   // 次フレームへ持ち越さない
	}

	out_updated_px.x = cl;
	out_updated_px.y = ct;
	out_updated_px.w = cr - cl;
	out_updated_px.h = cb - ct;

	// 実レンダ結果サイズで中央配置 (Elements は content の自然サイズで描く)
	auto vlim = _impl->view->limits();
	int actual_w = static_cast<int>(vlim.max.x);
	int actual_h = static_cast<int>(vlim.max.y);
	if (actual_w <= 0 || actual_w > _impl->view_w) actual_w = _impl->view_w;
	if (actual_h <= 0 || actual_h > _impl->view_h) actual_h = _impl->view_h;

	render_rect r;
	if (surface_w > 0 && surface_h > 0) {
		// アンカー配置: 0=端(margin)、 0.5=中央、 1=反対側端(margin)。
		//   pos = margin + (free - 2*margin) * anchor    (free = surface - actual)
		const int free_x = surface_w - actual_w;
		const int free_y = surface_h - actual_h;
		r.x = _impl->margin +
		      static_cast<int>((free_x - 2 * _impl->margin) * _impl->anchor_x);
		r.y = _impl->margin +
		      static_cast<int>((free_y - 2 * _impl->margin) * _impl->anchor_y);
		if (r.x < 0) r.x = 0;
		if (r.y < 0) r.y = 0;
	} else {
		r.x = 0;
		r.y = 0;
	}
	r.w = actual_w;
	r.h = actual_h;
	out_rect = r;
	_impl->last_rect = r;

	// (view->poll() は update() 側へ移動 — 描画スキップ時も毎フレーム回すため)

	_impl->last_buf_w_ = buffer_w_px;   // 蓄積 px 矩形の密度一致判定用
	_impl->last_buf_h_ = buffer_h_px;
	_impl->needs_render_ = false;   // 描画済み。 次の変化まで再描画不要
	_impl->clear_dirty();
	return true;
}

// --- 入力イベント転送 (surface logical 座標) ---

bool overlay_session::on_mouse_down(float sx, float sy, ce::mouse_button::what button, int mods)
{
	if (!active()) return false;
	_impl->needs_render_ = true;   // 入力は押下状態等の見た目を変え得る
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	// クリックは明確なマウス操作なのでナビ種別を戻す (on_mouse_move 参照)
	_impl->last_nav_source = impl::nav_source::mouse;
	// mouse バインド (既定: 右click→cancel)。 マッチしたら action を発火して
	// クリック自体は消費する (widget へは流さない)。 "none" は消費のみ。
	if (auto it = _impl->mouse_actions.find(static_cast<int>(button));
	    it != _impl->mouse_actions.end()) {
		_impl->dispatch_action(it->second);
		_impl->mouse_down_consumed = true;
		return true;
	}
	auto p = _impl->to_view(sx, sy);
	_impl->last_cursor = p;
	_impl->mouse_down = true;
	ce::mouse_button btn{
		.down = true,
		.num_clicks = 1,
		.state = button,
		.modifiers = mods,
		.pos = p
	};
	_impl->view->cursor(p, ce::cursor_tracking::hovering);
	_impl->view->click(btn);
	// **widget が受けたかを view に訊く。** 受けていないなら、ホストは
	// 自分の場面へ流してよい (地をクリックして本文を送る、など)
	_impl->mouse_down_consumed = _impl->view->click_was_handled();
	return _impl->mouse_down_consumed;
}

bool overlay_session::on_mouse_up(float sx, float sy, ce::mouse_button::what button, int mods)
{
	if (!active()) return false;
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	// mouse バインド対象ボタンは down 側で消費済みなので up も揃えて消費。
	if (_impl->mouse_actions.count(static_cast<int>(button))) {
		return true;
	}
	auto p = _impl->to_view(sx, sy);
	_impl->last_cursor = p;
	_impl->mouse_down = false;
	ce::mouse_button btn{
		.down = false,
		.num_clicks = 1,
		.state = button,
		.modifiers = mods,
		.pos = p
	};
	_impl->view->click(btn);
	// **押したときに合わせる。** press を widget が受けたなら release も
	// そちらのもの (ドラッグの途中で外へ出ても片方だけ漏らさない)
	const bool consumed = _impl->mouse_down_consumed;
	_impl->mouse_down_consumed = false;
	return consumed;
}

void overlay_session::on_mouse_move(float sx, float sy, int mods)
{
	if (!active()) return;
	// hover の hilite 変化は hovered_id_slot の変化 (update の矩形ダーティ) と
	// widget 自身の refresh(rect) で矩形として届くので、 移動イベント自体は
	// needs_render も立てない (widget 上を通らない移動・cursor-warp ナビの
	// 合成 move が毎回無変化の全面再描画になっていた)。 drag 中の見た目変化も
	// tracker widget が refresh(rect) を発行する契約。
	auto p = _impl->to_view(sx, sy);
	// カーソルが実際に動いたらナビ種別を mouse へ戻す。
	//
	// ここを更新しないと last_nav_source が key のまま張り付き、 一度でも
	// キー/パッドで操作した後は **マウスで hover フォーカスが動くたびに
	// カーソルを warp** してしまう。 warp がまた hover を動かすので、
	// 隣接する 2 項目の間でフォーカスとポインタが振動し続け、 グリッド状の
	// UI (ソフトウェアキーボード等) が操作不能になる。 実カーソルまで
	// 引きずられるためアプリ外のマウス操作にも影響する。
	// パッドの斜め入力でフォーカスが上下に振動するのも同じ経路
	// (warp の合成 move → hover → 再 warp)。
	//
	// ただし cursor-warp 自身が生む合成 move (着地点 = 直近の warp 先) は
	// 実マウスの移動ではないので mouse に戻さない。 戻してしまうと、 パッド
	// 長押し中に view 内部のオートリピートで動くフォーカスへは warp が掛からず
	// (host のキーイベントが来た瞬間だけ warp する)、 説明文などフォーカス連動の
	// 表示だけが先に進んでハイライト (hover) が置いていかれる。 実マウスの
	// 移動 (着地点と不一致) が来たら照合を解除して通常どおり mouse へ戻す。
	// ここへ来る move は常に実マウスの移動 (ホストはキー / パッドのナビで
	// OS の実カーソルを動かさない)。 かつては «自分が出した warp の折返しか» を
	// 座標で推測していたが、 OS を一往復しなくなったので判定ごと不要になった。
	const bool synthetic_warp_move = false;
	const bool nav_was_key = (_impl->last_nav_source == impl::nav_source::key);
	const bool moved_ = (p.x != _impl->last_cursor.x || p.y != _impl->last_cursor.y);
	if (em_nav_log()) {
		em_navlogf("  sess.move surface=(%.1f,%.1f) view=(%.1f,%.1f) last=(%.1f,%.1f)"
		           " target=(%.1f,%.1f) d=(%.1f,%.1f) synthetic=%d"
		           " moved=%d src=%s focus=%s",
		           sx, sy, p.x, p.y, _impl->last_cursor.x, _impl->last_cursor.y,
		           _impl->warp_target.x, _impl->warp_target.y,
		           p.x - _impl->warp_target.x, p.y - _impl->warp_target.y,
		           synthetic_warp_move ? 1 : 0, moved_ ? 1 : 0,
		           nav_was_key ? "key" : "mouse",
		           _impl->focused_id_slot ? _impl->focused_id_slot->c_str() : "");
		if (nav_was_key && !synthetic_warp_move && moved_)
			em_navlogf("  ** nav_source key -> mouse (実マウス扱い: 以後 hover が"
			           " フォーカスを動かし warp は掛からない)");
	}
	if (!synthetic_warp_move && moved_)
		_impl->last_nav_source = impl::nav_source::mouse;
	_impl->last_cursor = p;

	// 開いた直後の置きっぱなしポインタで初期フォーカスが流れないようにする
	// ゲートを、 実際にポインタが動いた時点で外す (impl::hover_gate 参照)。
	// 最初に届いた位置を「開いたときの位置」として控え、 そこから動いたら解除。
	if (_impl->hover_gate) {
		if (!_impl->hover_gate_seen) {
			_impl->hover_gate_pos  = p;
			_impl->hover_gate_seen = true;
		} else if (p.x != _impl->hover_gate_pos.x ||
		           p.y != _impl->hover_gate_pos.y) {
			_impl->hover_gate = false;
			_impl->view->hover_focus(true);
		}
	}
	const std::string focus_before_ =
		(em_nav_log() && _impl->focused_id_slot) ? *_impl->focused_id_slot : std::string();
	if (_impl->mouse_down) {
		ce::mouse_button btn{
			.down = true, .num_clicks = 1,
			.state = ce::mouse_button::left,
			.modifiers = mods,
			.pos = p
		};
		_impl->view->drag(btn);
	} else {
		_impl->view->cursor(p, ce::cursor_tracking::hovering);
	}
	if (em_nav_log() && _impl->focused_id_slot &&
	    *_impl->focused_id_slot != focus_before_)
		em_navlogf("  ** hover moved focus %s -> %s (synthetic=%d)",
		           focus_before_.c_str(), _impl->focused_id_slot->c_str(),
		           synthetic_warp_move ? 1 : 0);
	if (!_impl->mouse_down) _impl->check_pointer_reentry(p);
}

void overlay_session::on_mouse_wheel(float dx, float dy,
                                     float surface_mouse_x, float surface_mouse_y)
{
	if (!active()) return;
	_impl->needs_render_ = true;
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	auto p = _impl->to_view(surface_mouse_x, surface_mouse_y);
	// wheel バインド (既定: up/down→scroll_up/down = 従来の view->scroll 素通し)。
	// scroll_* は生 delta のまま流して滑らかさを保存、 それ以外の action
	// (page_next 等) はノッチ 1 回分として発火、 "none" は消費のみ。
	const int dir = (dy > 0.0f) ? +1 : (dy < 0.0f ? -1 : 0);
	if (dir != 0) {
		if (auto it = _impl->wheel_actions.find(dir);
		    it != _impl->wheel_actions.end()) {
			const std::string& act = it->second;
			if (act == "none") return;
			if (act == "scroll_up" || act == "scroll_down") {
				_impl->view->scroll(ce::point{ dx, dy }, p);
				return;
			}
			_impl->dispatch_action(act);
			return;
		}
	}
	_impl->view->scroll(ce::point{ dx, dy }, p);
}

void overlay_session::on_mouse_leave()
{
	if (!active()) return;
	_impl->needs_render_ = true;   // hover 解除で hilite が戻る
	_impl->dirty_full_ = true;   // 範囲不明 (全面)
	_impl->view->cursor(_impl->last_cursor, ce::cursor_tracking::leaving);
	_impl->se_ptr_in_focus = false;
}

bool overlay_session::on_key_down(ce::key_code key, int mods)
{
	if (!active()) return false;
	// 入力そのものでは needs_render を立てない。 見た目の変化は widget の
	// refresh(rect) / focus 変化 (update の矩形ダーティ) / fire 経由で
	// 矩形として届く (デスクトップの damage 駆動描画と同じ契約)。 無条件に
	// 立てると「変化なしのキー入力ごとに全面再描画」になり renderCount が
	// 操作中に過剰となる。
	if (em_nav_log() && _impl->last_nav_source != impl::nav_source::key)
		em_navlogf("  nav_source -> key (key down)");
	_impl->last_nav_source = impl::nav_source::key;
	// ESC の直接 begin_finish (hard-code) は撤廃。 既定バインド
	// escape→cancel が view の key shortcut (force=true) として登録されて
	// いるので、 view->key 経由で同じ「閉じる」に到達する (画面 JSON /
	// input_defaults.jsonc で差し替え・無効化可能)。
	ce::key_info ki{
		.key = key,
		.action = ce::key_action::press,
		.modifiers = mods
	};
	return _impl->view->key(ki);   // focus widget / shortcut が処理したら true
}

bool overlay_session::on_key_up(ce::key_code key, int mods)
{
	if (!active()) return false;
	// 変化は refresh(rect) 経由で届く (on_key_down 参照)。
	ce::key_info ki{
		.key = key,
		.action = ce::key_action::release,
		.modifiers = mods
	};
	return _impl->view->key(ki);
}

void overlay_session::on_text_input(const char* utf8_text)
{
	if (!active() || !utf8_text) return;
	// 変化は refresh(rect) 経由で届く (on_key_down 参照)。
	const char* p = utf8_text;
	const char* end = p + std::strlen(p);
	while (p < end) {
		std::uint32_t cp = decode_utf8(p, end);
		if (cp == 0) continue;
		ce::text_info ti{ .codepoint = cp, .modifiers = 0 };
		_impl->view->text(ti);
	}
}

bool overlay_session::on_pad_button(ce::pad_button button, bool down)
{
	if (!active()) return false;
	if (button == ce::pad_button::unknown) return false;
	// 変化は refresh(rect) 経由で届く (on_key_down 参照)。
	_impl->last_nav_source = impl::nav_source::key;
	bool const handled = _impl->view->pad_button_event({button, down});
	// 離しは押下を消費したかどうかに揃える (view は合成キーの離しを未処理で返す)。
	std::uint32_t const bit = 1u << static_cast<int>(button);
	if (down) {
		if (handled) _impl->pad_taken |= bit;
		else         _impl->pad_taken &= ~bit;
		return handled;
	}
	bool const taken = (_impl->pad_taken & bit) != 0;
	_impl->pad_taken &= ~bit;
	return taken || handled;
}

void overlay_session::on_pad_axis(ce::pad_axis axis, float value)
{
	if (!active()) return;
	if (axis == ce::pad_axis::unknown) return;
	// 入力そのものでは needs_render を立てない。 focus 移動 / 値変化は
	// poll 内の処理が refresh / focus 変化として矩形ダーティになる
	// (on_key_down 参照)。 スティックは保持中毎フレーム軸値が届くので、
	// ここで立てると保持中ずっと無変化の全面再描画が続いてしまう。
	// スティック/dpad 軸によるナビもキー系入力として扱う (deadzone 未満の
	// 微小ノイズは無視して mouse 判定を上書きしない)。
	if (value > 0.5f || value < -0.5f)
		_impl->last_nav_source = impl::nav_source::key;
	if (value < -1.0f) value = -1.0f;
	if (value >  1.0f) value =  1.0f;
	_impl->view->pad_axis_event({axis, value});
}

} // namespace elements_modal
