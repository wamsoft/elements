//---------------------------------------------------------------------------
//!@file elements_modal: 純粋 SDL + Elements + ThorVG モーダル UI
//
// 任意の SDL3 アプリから単体で利用できる JSON ベースモーダルダイアログ。
//
// 主要な公開 API:
//   - run_modal(): 独立 SDL_Window を立てて閉じるまでブロック
//   - overlay_session: 呼出側のサーフェスに描画するオーバーレイ
//   - init() / shutdown(): ThorVG + フォントの一括初期化
//
// 複数画面の JSON 駆動遷移を組むホストは、 別ヘッダも参照:
//   - <elements_modal/navigator.h>: 画面遷移ドライバ (resolve_transition / navigator)
//   - <elements_modal/effects.h>:   fade 用 ARGB クロスブレンド (blend_argb8888)
//
// パーツ演出 (要素の "animate" による移動/拡縮/回転/フェード) は overlay_session
// が内部で駆動する。 個別利用するなら:
//   - <elements_modal/tween.h>:     イージング/台形プロファイル + tween 再生器
//   - <elements_modal/transform.h>: 非 reflow の変換 proxy (xform_state / xform)
//   - <elements_modal/animator.h>:  tween で xform_state を駆動する animator
//
// SDL_Window/SDL_Renderer の所有権はライブラリ側、 呼出側は閉じるまで待つだけ。
//---------------------------------------------------------------------------
#ifndef ELEMENTS_MODAL_MODAL_H
#define ELEMENTS_MODAL_MODAL_H

// 入力イベント転送 API (overlay_session::on_*) は host 非依存な cycfi の入力型
// (mouse_button / key_code / pad_button / pad_axis) で受ける。 native (SDL /
// Win32 / …) → cycfi のマッピングはホストアダプタの責務。
#include <elements/base_view.hpp>
#include <elements/support/a11y.hpp>

// run_modal の config::parent が使う SDL_Window はポインタとしてのみ現れるので
// 前方宣言で足りる (win32 host ビルドは SDL3 を一切引かない)。 実体 (run_modal)
// は modal.cpp = SDL host 専用でのみ定義・ビルドされる。
struct SDL_Window;

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace cycfi::elements { class render_sink; }

namespace elements_modal {

//! @brief state widget の値型。 checkbox/toggle/slide → bool、
//!        input_box → string。 将来 slider → double 等で拡張予定。
using value_t = std::variant<bool, std::int64_t, double, std::string>;

//! @brief モーダル実行結果。
struct result
{
	//! 閉じるトリガとなった button の id。 Esc / × 閉じは空文字。
	std::string action;

	//! id を持つ state widget (checkbox / toggle_button / slide_switch /
	//! input_box 等) の最終値マップ。
	std::map<std::string, value_t> values;
};

//---------------------------------------------------------------------------
// overlay の配置 / 拡縮基準
//---------------------------------------------------------------------------

//! @brief overlay 提示時の配置 / 拡縮の基準 (JSON top-level "base")。
//!   window  : ホストのウィンドウ全面を基準にする (既定)
//!   content : ホストが定義するコンテンツ矩形を基準にする。 どの矩形を
//!             使うか (メイン画像の表示領域等) はホスト実装に委ねる。
//! 独立ウィンドウ (run_modal) では使用しない。 パース結果の受け渡しは
//! overlay_session::placement_base() を参照。
enum class overlay_base { window, content };

//---------------------------------------------------------------------------
// 画面遷移 (JSON 駆動ランナ用)
//---------------------------------------------------------------------------

//! @brief 画面遷移 1 件分の仕様。 JSON 上の string 短縮形 ("foo" / "<back>")
//! では target だけセットされ、 object 形式 ({"target": "...", "effect":
//! "fade", "duration": 200}) では effect / duration_ms も埋まる。
struct transition_spec
{
	//! 遷移先。 以下のいずれか:
	//!   "<name>"         — 山括弧不要 / マニフェストの screens 登録名で push
	//!   "<back>"         — 現画面を pop
	//!   "<exit>"         — アプリ終了
	//!   "<replace:name>" — 現画面を name にすげ替え (stack 不変)
	//!   "<stay>"         — 現画面を再 enter (stack 不変)
	std::string target;

	//! @brief 遷移先を変数から引く (任意)。 空 = 使わない。
	//!
	//! 指定すると、 遷移するときに VariableStore からこの名前の値を読み、
	//! **それを target として使う**。 値が空 / 未設定なら上の `target` へ
	//! 落ちるので、 既定を書いておける。
	//!
	//! 値の書きかたは `target` と同じ ("<back>" / "<stay>" / 画面名 …)。
	//!
	//! **同じ画面・同じ部品のまま、 ホストの状態で行き先だけ変えたい**
	//! ときに使う。 例えば «タイトルへ» を、 ゲーム中なら確認を挟みたいので
	//! "<stay>" にしてホストへ任せ、 タイトルから開いたときは "<back>" で
	//! 戻すだけ、 といった出し分け。
	//!
	//!     "go_title": { "target": "title", "target_var": "title_target" }
	//!     host: set_var("title_target", playing ? "<stay>" : "<back>")
	std::string target_var;

	//! 遷移エフェクト。 空文字 = なし (即切替)、 "fade" = クロスフェード、
	//! "universal" = rule 画像によるユニバーサルトランジション。
	//! 未対応エフェクトはホスト側で警告 + 即切替フォールバック。
	std::string effect;

	//! エフェクト所要時間 ms。 0 = ホスト既定 (= 200ms 程度)。
	int duration_ms = 0;

	//! effect=="universal" の rule 画像パス (グレースケール想定)。 解決・ロードは
	//! ホスト責務 (画面 JSON からの相対 / ホスト独自 VFS 等)。 空 = 未指定。
	std::string rule;

	//! effect=="universal" の境界ぼかし幅 (0-255、 rule 値スケール)。
	int vague = 64;
};

//! @brief アプリマニフェスト (entry + 画面レジストリ)。 別途用意した
//! app.jsonc 等から parse_app_manifest() で読み込む。
struct app_manifest
{
	//! 起点画面の名前 (screens のキー)。
	std::string entry;

	//! 画面名 → JSON ファイル相対パス。 ランナはこのマップから現画面の
	//! JSON ファイルを解決する。 相対パスは app.jsonc 自身のあるディレクト
	//! リからの相対と解釈すること推奨。
	std::map<std::string, std::string> screens;

	//! parse 成功時 true。 失敗時は entry / screens が空のまま戻る。
	bool ok = false;
};

//! @brief マニフェスト JSON 解析 (entry + screens レジストリ)。
//! 失敗時は ok=false のオブジェクトを返す (詳細は SDL_Log)。
app_manifest parse_app_manifest(const std::string& json_utf8);

//! @brief 言語連動フォント置換表の登録 (ホスト直登録口)。
//! json_utf8 は {"font_languages": {lang: {map, fallback}}} でも
//! 表そのもの {lang: {map, fallback}} でも良い (jsonc コメント可)。
//! 画面 JSON / app.jsonc の宣言と同じ経路で言語単位にマージ登録される。
//! 解析失敗で false (詳細はログ)。
bool apply_font_languages_json(const std::string& json_utf8);

//! @brief ホストの既定言語 (プロセス共通、 既定は空)。
//! 空でなければ、 画面を組み立てるときの初期言語になる (画面 JSON の "lang" より優先)。
//! 組み立てた後で overlay_session::set_language() するのと違い、 locale_variant の
//! id (focus_by_id / focus_nav の行き先) もその言語の子を指す。
void set_default_language(const std::string& lang);
const std::string& default_language();

//---------------------------------------------------------------------------
// テーマ (見た目の一括差し替え) — 仕様は docs/theming.md
//---------------------------------------------------------------------------

//! @brief 使用するテーマ名を実行時に指定する。 空文字で «指定なし»
//! (= app.jsonc の "theme" が使われる) に戻る。
//!
//! テーマは **画面を組むときに** 当たるので、 表示中の画面へ反映するには
//! 画面を組み直すこと (elements のテーマがプロセス全体で 1 つで、 一部の色は
//! スタイラの構築時に焼き込まれるため)。
void set_ui_theme(const std::string& name);

//! @brief set_ui_theme で指定されているテーマ名 (未指定なら空文字)。
std::string get_ui_theme();

//---------------------------------------------------------------------------
// リソースパスリゾルバ (マルチルート探索などのホスト注入点)
//---------------------------------------------------------------------------

//! @brief JSON 中の相対リソースパス (atlas / image / input_defaults 等) を
//! 実ファイルパスへ解決する関数。 rel = JSON に書かれた相対パス、
//! origin_base = その JSON の resource_base (overlay_session::start /
//! parse_from_string に渡されたベース。 末尾 '/'、 空のこともある)。
//! ホストはここで「origin 優先 → 他の登録ルート順」等の探索や、 アーカイブ
//! 内ファイルへのマッピング (吉里吉里 Storages 等) を実装できる。
//! 見つからない場合もエラーにせず「最有力のパス」を返すこと (呼び先の
//! ロード失敗ログに任せる)。
using resource_resolver = std::function<std::string(
	const std::string& rel,
	const std::string& origin_base)>;

//! @brief プロセス全体のリソースリゾルバを設定する。 未設定 (既定) の場合、
//! 相対パスは従来どおり origin_base 前置で解決される。 絶対パスと "mem://"
//! はリゾルバを通さず素通しなので考慮不要。
void set_resource_resolver(resource_resolver fn);

//! @brief 現在のリゾルバ (未設定なら空の function)。
const resource_resolver& get_resource_resolver();

//---------------------------------------------------------------------------
// 入力名の変換 (JSON の入力バインドと同じ語彙)
//
// 画面 JSON の "input"."bindings" で使う名前を、 そのまま enum に直す。
// ホストが「名前で入力を注入する」場面 (検証パネル / REPL / 自動テスト) でも
// 同じ表を使えるよう公開している。 native (SDL 等) → enum の変換は別物なので
// ホストアダプタ (sdl_input.h 等) を使うこと。
//---------------------------------------------------------------------------

//! @brief "enter" / "esc" / "a"-"z" / "0"-"9" / "f1"-"f12" / "left" 等を
//! key_code へ。 未知名は key_code::unknown。
cycfi::elements::key_code parse_key_code(const std::string& name);

//! @brief "a" / "b" / "dpad_up" / "lb" / "start" 等を pad_button へ。
//! 未知名は pad_button::unknown。
cycfi::elements::pad_button parse_pad_button(const std::string& name);

//! @brief "shift" / "ctrl" / "alt" / "super" / "action" を修飾ビットへ。
//! 未知名は 0 (OR して使う)。
int parse_modifier(const std::string& name);

//! @brief id 付き widget のイベント callback。
//!        button の click は is_button_click=true、 state widget の値変化は
//!        is_button_click=false で呼ばれる。 button の payload は空 (default
//!        構築の value_t = bool false 相当)、 state は実値。
//!
//!        overlay_session::start / config::on_event に渡せば、 結果集約
//!        (result) と並行して外部に通知される。 ホスト側が button click
//!        や値変化を即座に拾うのに使う。
using event_callback = std::function<void(
	const std::string& id,
	bool is_button_click,
	const value_t& payload)>;

//---------------------------------------------------------------------------
//! @brief ドラッグ通知。 widget に "drag_events": true を書いた要素で、
//!        押下 → 移動 → 離す の一連が id つきで届く。
//!
//!  «掴んで動かす» の **見た目** はホストを介さず組める (widget の
//!  "drag_at_var" が "x,y" を変数へ書き、 同じ変数を "at_var" に挿すと
//!  そのまま動く)。 このイベントは «どこで離したか» のような **判断**を
//!  ホスト側でしたいときに使う。
//!
//!  座標は view logical (画面 JSON に書いた座標系)。 phase ごとの意味:
//!    begin … 押下。 start と current は同じ
//!    move  … ドラッグ中。 押下したまま動いた分だけ届く
//!    end   … 離した。 current は離した位置
//---------------------------------------------------------------------------
struct drag_event
{
	enum class phase { begin, move, end };

	std::string id;         //!< widget の "id"
	phase       ph = phase::begin;
	float       x = 0.0f;   //!< 現在位置 (view 座標)
	float       y = 0.0f;
	float       dx = 0.0f;  //!< 前回の通知からの差分
	float       dy = 0.0f;
	float       start_x = 0.0f;  //!< 掴んだ位置
	float       start_y = 0.0f;
	int         modifiers = 0;   //!< 押されている修飾キー
};

//! @brief drag_event の通知先。 overlay_session::set_drag_callback() で設定。
using drag_callback = std::function<void(const drag_event&)>;

//! @brief 独立 SDL_Window 経由のモーダル実行設定。
struct config
{
	//! ウィンドウタイトル (UTF-8)。
	std::string title_utf8 = "Modal Dialog";

	//! ウィンドウサイズ (ピクセル)。 JSON の top-level "size" は無視される。
	int width  = 800;
	int height = 600;

	//! logical → pixel 倍率。 1.0 (デフォルト) で view extent = ウィンドウサイズ。
	//! 2.0 にすると view extent = width/2 × height/2 logical で、 内部ピクセル
	//! バッファだけ 2 倍密度で確保される (HiDPI 用)。
	float pixel_scale = 1.0f;

	//! モーダル親ウィンドウ。 nullptr なら親なし (z-order 固定なし)。
	//! 指定された場合 SDL_WINDOW_MODAL で生成し、 OS レベルで親側入力をブロック。
	SDL_Window* parent = nullptr;

	//! (deprecated, no-op) かつてはライブラリ内部でフォント走査を行っていた
	//! が、フォント登録は完全に呼出側の責務になった。 残しているのは API 互換の
	//! ため。 呼出側で `cycfi::elements::load_fonts_from_directory()` か
	//! `register_font()` を `run_modal()` 前に直接呼ぶこと。
	std::string font_directory;

	//! 任意のイベント通知 callback (overlay_session の external_cb と同じ役)。
	//! state widget の値変化、 および全 button click で発火する。
	//! "close_on_click": true な button click はこの callback 発火後に
	//! モーダル終了するので、 同じ id が `result::action` にも乗る。
	event_callback on_event;
};

//! @brief 独立 SDL_Window でモーダルダイアログを実行する。
//!        ダイアログが閉じるまでブロックする。
//! @param json_utf8  JSON テキスト (UTF-8)。 top-level の "size" は無視され、
//!                   ウィンドウサイズは cfg.width / cfg.height で決まる。
//! @param cfg        実行設定
//! @param out_result 結果格納先
//! @return true: 正常実行 / false: 起動失敗 (window 生成失敗 / JSON parse 失敗 等)
bool run_modal(const std::string& json_utf8,
               const config& cfg,
               result& out_result);

//! @brief ライブラリ全体の初期化 (ThorVG)。
//!        run_modal() が暗黙に呼ぶので明示呼出は通常不要。
//!
//!        フォント登録はこの関数では一切行わない (std::filesystem に依存しない
//!        方針のため)。 呼出側が `cycfi::elements::load_fonts_from_directory()`
//!        か `register_font()` / `register_font_buffer()` で必要なフォントを
//!        登録すること。 吉里吉里組み込み時は本体側 Storages 経由で登録する。
//!
//! @param font_directory     互換のため残してあるが現在は未使用。
//! @param load_default_fonts 互換のため残してあるが現在は未使用。
//! @return true: 成功 (already-initialized も成功扱い) / false: 失敗
bool init(const std::string& font_directory = {},
          bool load_default_fonts = true);

//! @brief ライブラリ全体の終了処理。 通常はプロセス終了時に自動。
void shutdown();

//---------------------------------------------------------------------------
//  アトラスのデコードキャッシュ (プロセス全体で 1 つ)
//---------------------------------------------------------------------------
//
// アトラス画像は `path + scale` をキーにデコード済み pixmap をキャッシュして
// 使い回す。 画面を切り替えても手放さない設計 (長時間プレイでヒープが断片化
// したあと大きな連続領域が取れずデコードが失敗するのを避けるため) なので、
// **場面の切れ目でホストが明示的に落とす口**がこれ。

//! @brief 常駐量を返す。
//! @param out_bytes  RGBA 展開後の合計バイト数
//! @param out_count  エントリ数
//! @param out_budget 現在の予算 (バイト)
void atlas_cache_stats(std::size_t& out_bytes, std::size_t& out_count,
                       std::size_t& out_budget);

//! @brief キャッシュを budget まで切り詰める。 0 で «使われていないものを全部»。
//! @return 解放できたバイト数。
//! @note 予算そのものは変えない (一時的な切り詰め)。 **表示中の画面が使っている
//!       atlas は参照が残るので捨てられない** — 画面を閉じた後に呼ぶこと。
std::size_t trim_atlas_cache(std::size_t budget_bytes);

//! @brief 予算を恒久的に変更する。 0 でキャッシュ無効 (毎回デコード)。
//!        下げた場合はその場で切り詰める。
void set_atlas_cache_budget(std::size_t budget_bytes);

//! @brief 実行時画像ストア ("mem://<key>") のバイトが差し替わったとき、その
//!        key を参照して構築済みの image widget を再デコードして即時反映する。
//!
//!        ホスト側が registerImage(key, ...) で mem:// バイトを更新した直後に
//!        呼ぶと、 表示中のセーブサムネイル等がその場で新しい絵へ差し替わる
//!        (画面を作り直さずに更新できる)。 未構築 / 失効した widget は無視。
//!
//! @param mem_key "mem://" スキームを除いたストアキー (例 "slot_thumb_5")。
void refresh_mem_image(const std::string& mem_key);

//! @brief フォーカスリング (フォーカス中の要素に lib が描く枠) の表示を
//!        アプリ全体で切り替える。 既定 true。
//!
//!        状態別の絵を自前で持つ画像 UI (PSD 由来の atlas_button / atlas_toggle
//!        など) では、 汎用の枠が素材の上に重なって邪魔になる。 画面単位ではなく
//!        タイトル全体の見た目方針なのでグローバルテーマのフラグとして持つ。
//!        button / slider / dial / thumbwheel の枠がまとめて消える
//!        (フォーカス自体は生きているのでキー/パッド操作は従来どおり)。
void set_focus_ring_enabled(bool on);

//! @brief 現在のフォーカスリング表示設定。
bool focus_ring_enabled();

//---------------------------------------------------------------------------
// セッション共有変数 — 画面をまたいで保つ値
//
// 変数ストアは画面ごとに作り直されるので、 設定画面をタブで渡り歩くと
// «さっき動かしたスライダー» が既定値へ戻ってしまう。 画面 JSON が
//
//     "shared_vars": ["cfg_*", "ui_lang"]
//
// と宣言すると、 一致する変数は**セッション共有ストアと双方向**になる:
// 画面を組むとき共有側の値で初期化し (画面の "vars" 既定より優先)、
// 以後その変数が変わるたび共有側へ書き戻す。 パターンは完全一致か、
// 末尾 '*' の前方一致。
//
// 共有側へ行くのは «変化として書かれた» 値だけで、 widget の初期値
// (JSON の "initial" / "value") は出ない。 «誰も触っていない項目» が
// 最初に開いた画面の既定で固定されてしまうのを避けるため。 スライダーの
// display_var のように «組んだ時点で計算して書く» 値は共有側にも出る。
//
// 「どの値を持ち回るか」は画面が決める (ホストの実装は不要)。 ゲーム本体の
// セーブデータへ落とすのはホストの仕事なので、 下の API で読み書きできる。
//---------------------------------------------------------------------------

//! @brief セッション共有変数を書く (画面が未構築でも可)。
void set_shared_var(const std::string& name, const std::string& value);

//! @brief セッション共有変数の現在値をすべて返す (セーブ用)。
std::map<std::string, std::string> shared_vars();

//! @brief セッション共有変数を捨てる (タイトルへ戻る / ロード直前など)。
void clear_shared_vars();

//---------------------------------------------------------------------------
// 差し替え可能アトラス — «同じ画面・違う絵の束»
//
// CG 鑑賞のグループタブのように、画面はそのままで絵の束だけ入れ替えたい
// ことがある。 画面 JSON でアトラスを
//
//     "atlases": { "cg": { "path": "atlas/cg_g0.png", "swappable": true } }
//
// と宣言しておくと、 ホストが実行時に別の 1 枚へ差し替えられる。 widget は
// 作り直さないので、 レイアウトもフォーカスもそのまま保たれる。
//
// **差し替え先は同じ矩形割りであること**。 widget が持つ frames / rect は
// 変わらないので、 絵の位置がずれると別の絵が出る。 uitool の
// `tools/image_atlas.py --uniform` が «どのグループでも同じ格子» に詰める。
//
// swappable なアトラスはパス単位のキャッシュに乗らない (中身を書き換えると
// 同じ絵を使う他の画面を巻き添えにするため)。 その代わり画面をまたいだ
// 使い回しは効かない。
//---------------------------------------------------------------------------

//! @brief 名前付きアトラスの絵を差し替える。 path は画面の resource_base 起点。
//! @return 差し替えられたか (未宣言 / 読込失敗なら false、 表示は変わらない)。
bool set_atlas_image(const std::string& name, const std::string& path);

//! @brief いま差し替えられるアトラス名の一覧 (検証パネル / REPL 用)。
std::vector<std::string> swappable_atlases();

//---------------------------------------------------------------------------
// overlay_session — 既存 SDL_Window/SDL_Renderer 等のサーフェス上に
// モーダルダイアログを動かす低レベル API。
//
// run_modal() は独自に SDL_Window を立てるが、 overlay_session は呼出側が
// 持つ任意のサーフェス (ARGB8888 ピクセルバッファ) に Elements ダイアログを
// 描画し、 SDL イベントは呼出側がディスパッチする形。 SDL3 を使うゲームの
// 「ゲーム画面の上にダイアログを被せる」用途や、 既存 SDL_Window を再利用
// したい場合に利用する。
//
// 呼出側が毎フレーム行うこと:
//   1. SDL イベントを on_mouse_*/on_key_*/on_text_input に転送 (surface 座標で)
//   2. render_to_buffer() でピクセルバッファに描画 (中央配置矩形が返る)
//   3. その矩形位置にテクスチャを表示 (host が SDL_Renderer / GL 等で)
//   4. finished() で完了を検出し get_result() を取得
//
// 再ラスタライズの抑止 (任意): 毎フレーム update() を呼び、 false (= 変化
// なし) のフレームは render_to_buffer() を省略して前回描画結果 (テクスチャ)
// をそのまま提示してよい。 update() を呼ばずに render_to_buffer() だけ呼ぶ
// 従来の形も後方互換で動く (内部で update 相当を実行する)。
//
// SDL 依存は座標型を `float` で受ける部分だけ。 button / mods 値は呼出側で
// SDL 定数 (SDL_BUTTON_LEFT 等 / SDL_KMOD_*) を渡してもらう想定。
//---------------------------------------------------------------------------
class overlay_session
{
public:
	overlay_session();
	~overlay_session();
	overlay_session(const overlay_session&) = delete;
	overlay_session& operator=(const overlay_session&) = delete;

	//! @brief モーダル開始。 JSON パース + element ツリー構築 + 内部 view 作成。
	//! @param json_utf8    JSON テキスト (UTF-8)
	//! @param view_width   view extent (logical 座標、 = dialog の希望論理サイズ)
	//! @param view_height  view extent (logical)
	//! @param pixel_scale  logical → pixel 倍率。 高密度レンダ用 (デフォルト 1.0)。
	//!                     render_to_buffer の buffer サイズは
	//!                     view_width * pixel_scale × view_height * pixel_scale
	//!                     を呼出側で確保する想定。
	//! @param external_cb  内部 result 集約と並行して即時通知する callback (任意)。
	//!                     button click は ESC 同様に finished()=true を引き起こす。
	//! @return true: 開始成功 / false: JSON parse 失敗等
	bool start(const std::string& json_utf8,
	           int view_width, int view_height,
	           float pixel_scale = 1.0f,
	           event_callback external_cb = {},
	           const std::string& resource_base = {});

	//! @brief 外部からの強制終了要求。 action は呼出側が指定 (空文字なら通常の
	//!        Esc 相当)。 要素に exit 演出 ("on":"exit") があれば、 即終了せず
	//!        exit 演出を再生し、 完了後に finished() が true になる (退場×遷移の
	//!        協調)。 exit 演出が無ければ即 finished()。
	void close(std::string action = {});

	//! @brief モーダルが描画 / 入力受け取り可能な状態か。 退場 (exit) 演出の
	//!        再生中は false (入力は受け付けないが描画 render_to_buffer は継続)。
	bool active() const;

	//! @brief モーダルが終了したか。 exit 演出があれば、 その完了後に true。
	bool finished() const;

	//! @brief 結果取得。 active() = false の後に意味を持つ。
	const result& get_result() const;

	//! @brief JSON の top-level "transitions" を読み取った辞書を返す。
	//! key = action id ("" = 空 action / Esc / B 等)、 value = 遷移仕様。
	//! ランナが get_result().action でキー lookup → 次画面を決める。
	//! 未定義なら空 map (ランナの既定挙動 = entry なら exit / 子なら back)。
	const std::map<std::string, transition_spec>& transitions() const;

	//! @brief 直前まで focus されていた id を返す。 何も focus されていない /
	//! focus poll 未稼働なら空文字列。 画面 close 時にホストが記録すれば、
	//! 再入時に focus_by_id() で復元できる。
	const std::string& focused_id() const;

	//! @brief 現在キーボードフォーカスを持つ要素がテキスト入力を消費するか
	//! (= 編集可能な input_box / text box が focus されているか)。 ホストは
	//! これを毎フレーム監視して、 モバイル等のオンスクリーンキーボードを
	//! 「テキスト欄に focus が入ったら表示 / 外れたら非表示」に駆動する。
	bool focus_consumes_text() const;

	//! @brief 直近の操作がキー / パッド (方向キー・十字・スティック等) か。
	//! マウス / タッチなら false、 まだ何も操作していなければ false。
	//! ホストは focus_consumes_text() と組み合わせて「十字で入力欄を通過した
	//! だけ」と「入力欄を押した」を見分け、 前者ではオンスクリーンキーボードを
	//! 決定ボタンまで出さない、 といった判断に使う。
	bool last_input_is_key_nav() const;

	//! @brief 指定 id の要素に focus を移す。 id が見つからなければ no-op。
	//! 起動直後 (start() 直後 / initial_focus を上書きしたい場面) や、
	//! ホスト主導の focus 復元に使う。
	//! 注: view::focus は遅延タスクなので、 直後にキー送出しても旧 focus に届く。
	//! 「focus してすぐ起動」したい場合は activate_by_id() を使う。
	void focus_by_id(const std::string& id);

	//! @brief id 付き widget を「登録順」に列挙する (UI ツリー dump 用)。
	//! 各要素は {id, type} (type は JSON の "type" 文字列)。 現在値は
	//! get_result().values を id で引く。
	struct widget_desc { std::string id; std::string type; };
	std::vector<widget_desc> list_widgets() const;

	//! @brief id 指定で widget を起動する。 focus を**即時適用**してから Enter を
	//! 送るので、 focus_by_id + on_key_down と違いその場で効く。 button は click、
	//! checkbox/toggle/slide_switch は値トグル相当。 id が無ければ false。
	bool activate_by_id(const std::string& id);

	//! @name 読み上げ (スクリーンリーダー対応、 docs/accessibility.md §4)
	//! 画面の読み上げ用ツリー。 部品の名前・役割・値は Elements の部品と JSON の
	//! "a11y" (と自動導出) から作られる。 OS へ出すときは accesskit_host 等の
	//! sink を a11y_sink() で差す (start の前でも後でもよい)。 sink が無くても
	//! a11y_snapshot() / a11y_dump_json() は使える (検証・REPL 用)。
	//! @{
	void a11y_sink(std::shared_ptr<cycfi::elements::a11y::sink> s);
	cycfi::elements::a11y::snapshot a11y_snapshot();
	//! AT と同じ経路で操作する (どのスレッドからでもよい。 実行は次の update)。
	void a11y_perform(cycfi::elements::a11y::node_id id,
	                  cycfi::elements::a11y::action act,
	                  cycfi::elements::a11y::action_arg arg = {});
	//! 文字列版 (REPL / パネル用): node は dump の "id" ("btn_save" / "#<hex>")、
	//! action は "click" / "focus" / "increment" / "decrement" / "set_value"。
	//! arg は set_value の値 (数値として読めれば数値、 常に文字列としても渡す)。
	//! node / action が見つからなければ false。
	bool a11y_perform(const std::string& node, const std::string& action,
	                  const std::string& arg = {});
	//! 読み上げさせる (live region)。
	void announce(const std::string& text, bool assertive = false);
	//! ツリーを JSON で (docs/accessibility.md §5 の形)。
	std::string a11y_dump_json();
	//! @}

	//! @brief i18n: 実行中の表示言語を切り替える (EUI Phase 2)。
	//! JSON top-level "strings" の対応表を持つ画面で、 "text_id" を指定した
	//! 全 label の表示文字列をその場で lang のものに更新する (text_var と同じ
	//! subscribe 機構)。 次フレームの render_to_buffer で反映される。 "strings"
	//! 未定義の画面では no-op。 lang は対応表の言語キー ("ja" / "en" 等)。
	//! 画面遷移をまたいで言語を保ちたい場合、 ホストは現在言語を保持して
	//! 新画面の start() 後に再度呼ぶ (各画面は毎回作り直されるため)。
	void set_language(const std::string& lang);

	//! @brief ドラッグ通知の receiver を設定する ("drag_events": true の widget)。
	//! start() の前後どちらで呼んでもよい (差し替えも可。 空で解除)。
	void set_drag_callback(drag_callback cb);

	//! @brief 現在の表示言語。 一度も set_language していない場合は JSON の
	//! "lang"、 それも無ければ空文字列。
	const std::string& language() const;

	//! @brief i18n: この画面が持つ言語コードの一覧 (top-level "strings" に
	//! 現れる lang キーの和集合、 辞書順)。 "strings" 未定義なら空。
	//! ホストが言語切替 UI を組むのに使う (どの言語を出せる画面か)。
	std::vector<std::string> languages() const;

	//! @brief 画面が使っている変数 1 件の記述 (list_vars() の要素)。
	struct var_desc
	{
		//! 変数名。
		std::string name;
		//! 現在値 (一度も書かれていなければ空文字列)。
		std::string value;
		//! この変数を参照している {要素 id, 参照の種類}。 種類は JSON の
		//! キーそのもの ("text_var" / "visible_var" / "vars_on_focus" 等)。
		//! id は「いちばん近い祖先の id」なので、 id 無しの子要素での参照も
		//! どのパーツの話か辿れる。 空 = どこからも参照されていない
		//! (ホストが set_var で作っただけの変数)。
		std::vector<std::pair<std::string, std::string>> used_by;
	};

	//! @brief 画面が使っている変数の一覧 (名前順)。 JSON から集めた参照表と
	//! 変数ストアの現在値をマージしたもの。 参照だけあって一度も書かれて
	//! いない変数、 逆に参照は無いがホストが書いた変数、 どちらも載る。
	//! 検証ツール / デバッグパネルが「この画面の変数」を出すのに使う。
	std::vector<var_desc> list_vars() const;

	//! @brief 変数の現在値を取る。 未知の変数なら false (out は触らない)。
	bool get_var(const std::string& name, std::string& out) const;

	//! @brief 変数が変わったときに呼ばれる観測フック。 set_var だけでなく
	//! vars_on_focus やスライダの value_var 書込など、 全ての書込経路で
	//! 発火する (同値書込では発火しない)。 画面ごとに設定し直すこと
	//! (各画面で session は作り直されるため)。 空の function で解除。
	//! 注: コールバックはレンダリング中に呼ばれうるので、 中で画面を
	//! 作り直すような操作はせず、 通知の記録に留めること。
	using var_watcher =
		std::function<void(const std::string& name, const std::string& value)>;
	void set_var_watcher(var_watcher fn);

	//! @brief 変数 store への書込 (text_var label の動的更新)。
	//! JSON で "text_var": name を指定した label が subscribe している変数を
	//! ホスト側から書き換える。 値が変わった label は次フレームの
	//! render_to_buffer で再描画される。 未知の変数名は store に追加される
	//! だけで無害 (subscriber なし)。 vars_on_focus と同じ store を共有する。
	void set_var(const std::string& name, const std::string& value);

	//! @brief パーツ演出 ("animate") を発火トリガ名で明示再生する。
	//! @param trigger "enter" / "focus" / "select" / "exit"。
	//! @param id      対象要素 id。 空なら同トリガの全束縛を発火。 focus/select は
	//!                要素 id 紐付けなので id 一致 (または束縛側 id 空) のものだけ。
	//! enter/focus/select は通常 overlay_session が自動駆動する (画面表示・focus
	//! 変化・button click)。 これは退場 (exit) 演出や、 ホスト独自タイミングでの
	//! 手動発火に使う。 exit と画面遷移の協調 (再生完了を待つ等) はホスト責務。
	void play_animation(const std::string& trigger, const std::string& id = {});

	//! @brief view extent を変更 (window resize 等)。
	void notify_view_resize(int new_view_width, int new_view_height);

	//! @brief 描画矩形 (surface logical 座標、 中央配置済み)。
	struct render_rect
	{
		int x = 0;
		int y = 0;
		int w = 0;
		int h = 0;
	};

	//! @brief 編集フォーカスのあるテキスト要素のキャレット位置。
	//!        IME の変換ウィンドウ / 変換候補ウィンドウを入力位置へ寄せるために
	//!        ホストが読む (Win32 なら ImmSetCompositionWindow /
	//!        ImmSetCandidateWindow、 SDL なら SDL_SetTextInputArea へ流す)。
	//!        座標は surface 論理座標
	//!        (render_to_buffer が返す矩形と同じ空間)。
	//!        直近の描画結果から取るので、 focus した直後の 1 フレームは偽を返す。
	//! @param out_caret キャレット (細い縦棒) の矩形
	//! @param out_area  テキスト領域の矩形 (候補窓が避けるべき範囲)
	//! @return 有効な値が取れたら真
	bool focus_text_caret(render_rect& out_caret, render_rect& out_area) const;

	//! @brief 毎フレームの状態更新 (変数/hover poll・focus/hover 変化検出・
	//!        演出 tick・退場演出の完了検出・view の遅延タスク実行)。
	//!        render_to_buffer から分離された「描画しないフレームでも止めては
	//!        いけない」処理の集合。 再ラスタライズ抑止を行うホストは毎フレーム
	//!        これを呼び、 戻り値が false のフレームは render_to_buffer を省略
	//!        して前回の描画結果 (テクスチャ) をそのまま提示してよい。
	//!        呼ばずに render_to_buffer を呼んだ場合は内部で自動実行される
	//!        (後方互換 — 従来ホストは無変更で従来どおり動く)。
	//! @return 見た目に影響する変化があり再描画が必要か (needs_render() と同値)。
	bool update();

	//! @brief 再描画が必要か。 入力転送 / focus・hover 変化 / 演出 tick /
	//!        set_var・set_language の実変化 / view 内部の refresh 要求
	//!        (キャレット点滅等) で立ち、 render_to_buffer の成功で下りる。
	bool needs_render() const;

	//! @brief 明示的な再描画要求。 セッションから観測できない外部要因
	//!        (refresh_mem_image による mem:// 画像の差替等) の後にホストが呼ぶ。
	void invalidate();

	//! @brief パッド軸ナビ (dpad/スティックによる focus 移動 + リピート) の
	//!        有効/無効。 複数セッションを重ねるホストは、 入力対象の最前面
	//!        セッションだけ true、 背面は false を毎フレーム設定する。 これに
	//!        より、 上に別画面を開いた瞬間に押しっぱなしだった方向キーで背面の
	//!        フォーカスが動き続ける現象を防ぐ。
	void set_pad_nav_active(bool on);

	//! @brief ピクセルバッファに描画 + サーフェスへの貼付位置を計算。
	//!        描画密度は buffer サイズ ÷ view logical サイズから毎回導出する。
	//!        呼出側は任意の密度で buffer を確保してよい (最終 present サイズで
	//!        確保すればその密度で直接ラスタライズされ、 縮小 present 前提の
	//!        過剰レンダリングを避けられる)。 view_width * pixel_scale で確保
	//!        すれば start() 時の指定どおり (後方互換)。
	//! @param pixel_buffer  ARGB8888 (LE = BGRA byte order) の書き込み先
	//! @param buffer_w_px   バッファ幅 (ピクセル)。 view とアスペクト一致想定
	//! @param buffer_h_px   バッファ高 (ピクセル)
	//! @param surface_w     呼出側サーフェスの幅 (logical)。 中央配置の基準。
	//!                      通常 = ウィンドウクライアント領域 logical サイズ。
	//! @param surface_h     呼出側サーフェスの高さ (logical)
	//! @param out_rect      描画された矩形 (surface logical 座標)。 呼出側は
	//!                      この位置にテクスチャを表示する。
	//! @return true: アクティブなので継続描画 / false: 終了済み (描画なし)
	bool render_to_buffer(std::uint32_t* pixel_buffer,
	                      int buffer_w_px, int buffer_h_px,
	                      int surface_w, int surface_h,
	                      render_rect& out_rect);

	//! @brief render_to_buffer の部分再描画版。 蓄積ダーティが矩形で特定
	//!        できる場合 (キャレット点滅等の view refresh(rect) 契機のみ)、
	//!        buffer のその矩形だけをクリアし、 クリップを掛けて再描画する。
	//!        out_updated_px には実際に書き換えた buffer 内ピクセル矩形が
	//!        返る (全面時は buffer 全体)。 ホストはこの矩形だけをテクスチャへ
	//!        部分アップロードしてよい。
	//!        前提: pixel_buffer に**前回描画の内容がそのまま残っている**こと
	//!        (ホストが layer 単位の staging を保持している場合のみ使う)。
	//!        buffer サイズが前回と異なる場合・全面ダーティ時は自動的に
	//!        全面クリア + 全面描画にフォールバックする。
	bool render_to_buffer_partial(std::uint32_t* pixel_buffer,
	                              int buffer_w_px, int buffer_h_px,
	                              int surface_w, int surface_h,
	                              render_rect& out_rect,
	                              render_rect& out_updated_px);

	//! @brief 描画命令の受け口 (cycfi::elements::render_sink) を差し込む。
	//!        設定中は render_to_buffer(_partial) が画素バッファへ描かずに、
	//!        命令を受け口へ渡す (pixel_buffer は nullptr でよい。大きさの
	//!        引数はそのまま使う)。部分再描画では、受け口側の描画先に前回の
	//!        内容が残っていること。nullptr で外す。受け口は描画の間だけ
	//!        生きていればよい (session は所有しない)。
	void set_render_sink(cycfi::elements::render_sink* sink);

	//! @brief 直近の render_to_buffer で計算された描画矩形 (surface logical)。
	//!        on_mouse_* に渡す座標は surface logical 座標で渡せば、 内部で
	//!        この矩形位置を引いて view local 座標に変換する。
	render_rect get_current_rect() const;

	//! @brief cursor-warp ナビ: キー/パッド由来のフォーカス変化のワンショット
	//!        取得。 "input":{"cursor_warp":true} (input_defaults.jsonc 可) の
	//!        画面で、 キー/パッド入力によりフォーカスが移動した後の
	//!        render_to_buffer で 1 回だけ true を返し、 新フォーカス要素の
	//!        focus hot point (**surface logical 座標**) を返す。 ホストは
	//!        これを実マウスカーソルの warp 先に使う (取得で消費される)。
	//!        マウス由来 (hover_focus) の移動では発火しない。
	//! @return true: 未消費のフォーカス移動があった / false: なし
	//! @brief 軸ナビ (パッド十字 / スティック) のリピート既定をホストから与える。
	//!
	//! **start() より前に呼ぶこと。** 画面 JSON の
	//! `"input": { "repeat_delay_ms", "repeat_rate_ms" }` があればそちらが優先。
	//! ホスト (エンジン) 側にパッドのリピート設定があるとき、 UI のカーソル送りを
	//! それに合わせるための口。 これが無いと、 ホストのリピート設定を変えても
	//! UI のナビ速度だけ変わらない (ホストのリピートは軸値の再代入にしかならず、
	//! 送りを作るのは view::process_pad_axes のタイマなので)。
	//! @param delay_ms 押してから 2 回目までの待ち (<=0 で既定のまま)
	//! @param rate_ms  2 回目以降の間隔 (<=0 で magnitude 連動の既定)
	void set_axis_repeat_default(int delay_ms, int rate_ms);

	bool take_key_focus_move(float& out_surface_x, float& out_surface_y);

	//! @brief 入力フォーカス (キーボード/パッドの届き先) を得直したときに
	//!        呼ぶ。 上に載っていたダイアログが閉じて自分が最前面へ戻った
	//!        ような場合、 こちらのフォーカスは動いていないため
	//!        take_key_focus_move は発火せず、 実マウスカーソルは閉じた
	//!        ダイアログの位置に取り残される (hover 表示だけ別要素に付く)。
	//!        この関数は現在のフォーカス要素に対して
	//!          ・直前がキー/パッド操作なら warp を 1 回積む
	//!          ・そうでなければカーソルを動かさず hover だけ合成する
	//!        ことで表示を一致させる。 cursor_warp 無効の画面では何もしない。
	void notify_input_focus_gained();

	//! @brief content の自然サイズ (view limits の min、 logical 座標) を取得。
	//!        run_modal が独立ウィンドウを内容サイズに縮めるのと同じ値で、
	//!        ホストが overlay の view extent を内容にフィットさせて上下の
	//!        余白を消すのに使う。 start() 後に呼ぶこと。
	//! @return true: 取得成功 (view 構築済み) / false: 未開始
	bool measure_content(int& out_w, int& out_h) const;

	//! @brief JSON top-level "align" / "margin" で指定された配置アンカーを返す。
	//!        アンカーは 0 = 左/上、 0.5 = 中央 (既定)、 1 = 右/下。 margin は
	//!        非中央アンカー時のサーフェス端からの余白 px。
	//!
	//!        画面が surface に収まる場合は render_to_buffer が内部で適用する。
	//!        **画面が surface より大きくホスト側が縮小して提示する場合は、
	//!        ホストがこの値を見て配置する** (字幕窓のように「下端に寄せたい」
	//!        ケース。 ホストが中央固定にしていると align が効かなくなる)。
	void placement(float& out_anchor_x, float& out_anchor_y,
	               int& out_margin) const;

	//! @brief JSON top-level "base" で指定された配置 / 拡縮の基準を返す。
	//!        "content" 指定時のみ overlay_base::content、 それ以外 (未指定
	//!        含む) は overlay_base::window。 ホストは placement() と併せて
	//!        提示位置・倍率の決定に使う。
	overlay_base placement_base() const;

	// --- SDL イベント転送 (surface logical 座標で渡す) ---

	//! button = cycfi::elements::mouse_button::what (left/middle/right)、
	//! mods は cycfi::elements の mod_shift / mod_control / mod_alt の OR。
	//! native (SDL_BUTTON_* / SDL_KMOD_* 等) からの変換はホストアダプタが行う。
	//! @return true: widget / mouse バインドが消費した / false: 未処理。
	//!         on_key_down と同じ約束で、ホストは非モーダル時に未処理の
	//!         クリックをゲームへ素通しできる (ADV の «本文を送る» など)。
	//!         press が消費されたときは release も揃えて消費する。
	bool on_mouse_down(float surface_x, float surface_y,
	                   cycfi::elements::mouse_button::what button, int mods);
	bool on_mouse_up  (float surface_x, float surface_y,
	                   cycfi::elements::mouse_button::what button, int mods);
	//! @note ここへ来る move は **常に実マウスの移動**である前提。
	//!       キー / パッドのナビでカーソルを «動かした» ことをホストが伝えたい
	//!       場合は、 mouse move ではなく take_key_focus_move の結果として
	//!       ホスト側が位置を持つこと (krkrz は OS の実カーソルを動かさず
	//!       «仮想カーソル位置» を更新する)。 かつては「ホスト自身が出した
	//!       warp の折返しか」を伝える synthetic 引数があったが、 OS を一往復
	//!       しなくなったので不要になった。
	void on_mouse_move(float surface_x, float surface_y, int mods);
	void on_mouse_wheel(float dx, float dy,
	                    float surface_mouse_x, float surface_mouse_y);
	void on_mouse_leave();
	void notify_surface_resize(int new_w, int new_h) { (void)new_w; (void)new_h; }
	// (notify_surface_resize は将来 surface 全体の resize 対応用、 現状未実装)

	//! key = cycfi::elements::key_code (host 非依存な GLFW 系スキーム)。
	//! mods は mod_shift / mod_control / mod_alt の OR。 native keycode →
	//! key_code の変換はホストアダプタが行う (SDL 版は sdl_key_to_ce 等)。
	//! @return true: ダイアログが入力を消費した (Esc / focus widget が処理) /
	//!         false: 未処理。 ホスト側はこれを見て、 非モーダル時に未処理キーを
	//!         ゲームへ素通しできる (キーボードフォーカスの pass-through)。
	bool on_key_down(cycfi::elements::key_code key, int mods);
	bool on_key_up  (cycfi::elements::key_code key, int mods);

	//! UTF-8 テキスト入力 (SDL_EVENT_TEXT_INPUT の text)。
	void on_text_input(const char* utf8_text);

	//! ゲームパッドの離散ボタンイベント。 button は cycfi::elements::pad_button
	//! (a/b/x/y/dpad_*/lb/rb/… )、 down は press=true / release=false。
	//! unknown は内部で無視される。 native (SDL_GAMEPAD_BUTTON_* 等) からの変換は
	//! ホストアダプタが行う。
	//! @return true: 消費 / false: 何もしなかった (ホストはゲーム等へ回してよい)。
	//!   十字は「フォーカスを動かせる (arrow_focus_nav) か、 フォーカス中の
	//!   要素に届く」ときだけ消費する。 それ以外のボタンは割り当て (ショート
	//!   カット / キー合成) が処理したときだけ消費する。 離しは押下を消費した
	//!   かどうかに揃える (押下だけ UI が取って離しがゲームへ漏れる、 を起こさない)。
	bool on_pad_button(cycfi::elements::pad_button button, bool down);

	//! ゲームパッドのアナログ軸イベント。 axis は cycfi::elements::pad_axis
	//! (left_x/left_y/right_x/right_y/lt/rt)、 value は正規化済み [-1.0, +1.0]
	//! (トリガは 0..1)。 native の生値 (SDL int16 等) → 正規化はホストアダプタが行う。
	void on_pad_axis(cycfi::elements::pad_axis axis, float value);

private:
	struct impl;
	std::unique_ptr<impl> _impl;

	// render_to_buffer / render_to_buffer_partial の共通実装
	bool render_to_buffer_impl(std::uint32_t* pixel_buffer,
	                           int buffer_w_px, int buffer_h_px,
	                           int surface_w, int surface_h,
	                           render_rect& out_rect,
	                           bool allow_partial,
	                           render_rect& out_updated_px);
};

} // namespace elements_modal

#endif
