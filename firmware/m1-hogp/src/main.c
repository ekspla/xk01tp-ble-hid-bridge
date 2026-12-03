/* main.c - Application main entry point */

/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <zephyr/types.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/usb/class/usb_hid.h>
#if defined(CONFIG_ROBA_INJECT)
#include <zephyr/drivers/uart.h>
#endif

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <bluetooth/gatt_dm.h>
#include <zephyr/sys/byteorder.h>
#include <bluetooth/scan.h>
#include <bluetooth/services/hogp.h>
#include <dk_buttons_and_leds.h>

#include <zephyr/settings/settings.h>
#include <zephyr/sys/reboot.h>

/* デバッグログ。CONFIG_ROBA_DBG 有効時のみ printk を出す(既定 off)。
 * 致命的エラーログは生 printk のまま残し、診断用の冗長ログのみ dbg() で囲う。
 * 無効時も `if (0)` 経由で引数を型検査・使用扱いにし、診断専用の addr 等が
 * -Wunused-but-set-variable で警告/エラーにならないようにする。 */
#if defined(CONFIG_ROBA_DBG)
#define dbg(...) printk(__VA_ARGS__)
#else
#define dbg(...) do { if (0) { printk(__VA_ARGS__); } } while (0)
#endif

/* CX-40 唯一の物理ボタン(P1.6 = sw0)。bond 全消去専用(3 秒長押し)に割り当てる。 */
#define KEY_BOND_CLEAR_MASK DK_BTN1_MSK

/* bond クリアと判定する長押し時間。誤操作防止のためこれ未満の押下は無視する。 */
#define BOND_CLEAR_HOLD_MS 3000

/* CX-40 の LED ピン(いずれも active-low: raw LOW = 点灯)。
 *   LED1 = P0.6 : 接続/スキャン状態の主表示
 *   LED2 = P0.8 : エラー一時表示 */
#define LED1_PIN 6
#define LED2_PIN 8

static struct bt_conn *default_conn;
static struct bt_hogp hogp;

/* 相手固定の状態(bondable ゲート方式)。
 *   pairing_mode=true  : bond 無し。bondable=on で HIDS UUID 広告から新規 bond する。
 *   pairing_mode=false : bond 有り。bondable=off にし、知らない HIDS が来ても新規
 *                        ペアリングできず security 失敗で自然に切れる。bonded な roBa
 *                        は既存鍵で暗号化されるので普通に繋がる(=bonded 相手のみ使う)。
 * pairing_mode を変えるたびに bt_set_bondable(pairing_mode) を呼んで連動させる。 */
static bool pairing_mode = true;

/* --- LED ステートマシン -------------------------------------------------- */

/* gpio0 デバイス(LED1=P0.6 / LED2=P0.8 を直 raw 駆動)。main() で取得・configure する。 */
static const struct device *led_gpio;

/* LED が示す接続状態。点滅周期は led_timer の周期で表現する。 */
enum led_state {
	LED_STATE_PAIRING,   /* bond 無し・新規受付中: LED1 速い点滅(周期 200ms) */
	LED_STATE_SCANNING,  /* bond 有り・未接続でスキャン中: LED1 ゆっくり点滅(周期 1s) */
	LED_STATE_CONNECTED, /* 接続済み: LED1 常時点灯 */
};

static enum led_state led_cur_state = LED_STATE_PAIRING;
static bool led1_phase;     /* 点滅時の現在 on/off フェーズ */

/* raw LOW = 点灯 / raw HIGH = 消灯(active-low)。device 未取得時は何もしない。 */
static void led_raw(uint8_t pin, bool on)
{
	if (led_gpio) {
		gpio_pin_set_raw(led_gpio, pin, on ? 0 : 1);
	}
}

/* led_timer の周期満了ごとに LED1 の物理状態を更新する(状態に応じて常時点灯 or トグル)。 */
static void led_timer_expiry(struct k_timer *timer);
static K_TIMER_DEFINE(led_timer, led_timer_expiry, NULL);

/* 状態ごとの LED1 点滅半周期(ms)。CONNECTED は点灯固定なので長め(更新頻度を落とす)。 */
static uint32_t led_half_period_ms(enum led_state st)
{
	switch (st) {
	case LED_STATE_PAIRING:
		return 100;  /* 周期 200ms = 速い点滅 */
	case LED_STATE_SCANNING:
		return 500;  /* 周期 1s = ゆっくり点滅 */
	case LED_STATE_CONNECTED:
	default:
		return 500;  /* 点灯固定(タイマは LED2 エラー点滅監視に使う) */
	}
}

static void led_timer_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	/* LED1: 接続済みは常時点灯、それ以外はトグル。 */
	if (led_cur_state == LED_STATE_CONNECTED) {
		led_raw(LED1_PIN, true);
	} else {
		led1_phase = !led1_phase;
		led_raw(LED1_PIN, led1_phase);
	}
}

/* LED の状態を切り替え、点滅周期を張り直す。connected/disconnected/security
 * イベントから呼ぶ。CONNECTED は即点灯、その他は phase=on から開始する。 */
static void led_set_state(enum led_state st)
{
	led_cur_state = st;
	led1_phase = true;          /* 点滅は点灯フェーズから始める */
	led_raw(LED1_PIN, true);    /* どの状態も LED1 点灯から開始 */

	uint32_t half = led_half_period_ms(st);

	k_timer_start(&led_timer, K_MSEC(half), K_MSEC(half));
}

/* 低遅延 connection interval。既定(BT_LE_CONN_PARAM_DEFAULT)は 30-50ms で各 HID
 * レポートがその間隔分遅延するため、最速の 7.5ms に固定して直 BLE より詰める
 * (Logi レシーバ流: 両端を握って最速・一定に詰める)。
 *   interval_min = 6  (x1.25ms = 7.5ms)
 *   interval_max = 6  (x1.25ms = 7.5ms) … min=max で 7.5ms 固定を狙う
 *   latency      = 0
 *   timeout      = 400 (x10ms = 4s) … 既定と同じ supervision timeout
 * roBa(peripheral)が min=max=6 を受理しない可能性に備え、le_param_updated ログで
 * 7.5ms に着地しない場合は (6,9) 等に緩める。今回は (6,6) で攻める。 */
static const struct bt_le_conn_param fast_conn_param =
	BT_LE_CONN_PARAM_INIT(6, 6, 0, 400);

/* USB HID device(BLE-HID → USB-HID 透過ブリッジの出力先)。
 * 相手の実 Report Map をそのまま USB に流す単一インスタンス。M2 Step C で roBa
 * 決め打ち(report id 1/2/3 + マウス累積)を撤去し、任意の BLE HID 機器の input
 * report を byte 透過で USB へ流す汎用経路にした。multi-report descriptor では
 * report ID を前置し、single-report descriptor では body のみを送る。 */
static const struct device *hid_dev;

/* USB IN EP は単一なので、全 input report(keyboard/mouse/consumer/その他)を「EP が
 * 空いた時に1本ずつ送る」直列キューに集約する。送信は hid_pump() に一本化し、EP 完了
 * 通知 int_in_ready が次の1本をキックする producer-consumer 方式。これにより
 * busy リトライ起因の重複送信と取りこぼしを排除し、BLE 到着順をそのまま保つ。 */

/* 全 input report のリングバッファ(byte 透過)。
 * buf = (report ID を使う機器なら report_id 前置 +) body。
 * 汎用機では report が大きい可能性があるため buf は 64 byte に拡張する
 * (HID interrupt IN EP の MPS 上限相当。通常の HID report は数十 byte 以内)。
 * len は uint8_t のままで 64 まで表現可。
 * HID_Q_LEN は 16→32 に拡張: マウスを累積せず離散 report として 1 件ずつ積むため
 * 高頻度トラックボールで件数が増える。1ms USB poll + ep_in_flight 完了駆動の drain が
 * 追いつかない瞬間のバースト吸収余裕を増やす(accumulator は復活させない方針)。
 * 32 × 64B = 2KB RAM、許容範囲。 */
#define HID_Q_LEN 32
struct hid_item {
	uint8_t len;
	uint8_t buf[64];
};
static struct hid_item hid_q[HID_Q_LEN];
static uint8_t q_head;
static uint8_t q_tail;

/* IN EP に送信中(int_in_ready 待ち)フラグ。 */
static bool ep_in_flight;

/* notify cb(BT 文脈)と int_in_ready cb(USB 文脈)の競合保護。 */
static struct k_spinlock hid_lock;

#if defined(CONFIG_ROBA_QSTATS)
/* 診断用: キュー最大水位(hwm)と drop 累計。per-report ログは一切出さず(あれが
 * 洪水の元凶)、2 秒ごとの summary timer が printk で 1 行だけ吐く。CONFIG_ROBA_DBG
 * とは独立なので、非 DBG ビルド(per-report 沈黙)のまま水位/drop だけ観測できる。 */
static uint8_t  q_hwm;
static uint32_t q_drops;

static void qstats_timer_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	k_spinlock_key_t key = k_spin_lock(&hid_lock);
	uint8_t hwm = q_hwm;
	uint32_t drops = q_drops;
	uint8_t depth = (uint8_t)((q_head + HID_Q_LEN - q_tail) % HID_Q_LEN);

	q_hwm = depth;   /* 直近水位から測り直す(各 2 秒窓のピークを見る) */
	k_spin_unlock(&hid_lock, key);

	printk("qstats: hwm=%u drops=%u\n", hwm, drops);
}
static K_TIMER_DEFINE(qstats_timer, qstats_timer_expiry, NULL);
#endif /* CONFIG_ROBA_QSTATS */

/* Modified for iClever BK08 KB
 * iClever IC-BK08 KB's Report Map (501 bytes).
 * 5 Report IDs:
 *   ID1 = Keyboard (11 byte body)
 *   ID2 = Consumer (4 byte body)
 *   ID3 = Generic Desktop Ctrls (1 byte body)
 *   ID5 = Mouse (6 byte body)
 *   ID6 = Digitizer (21 byte body).  Do not subscribe this report.
 */
static const uint8_t roba_hid_report_desc[] __maybe_unused = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 
    0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x03, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x75, 0x01, 0x95, 0x05, 0x91, 0x02, 
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x06, 
    0x81, 0x00, 0x09, 0x05, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x02, 0xb1, 0x02, 0xc0, 0x05, 0x0c, 0x09, 0x01, 0xa1, 
    0x01, 0x85, 0x02, 0x75, 0x10, 0x95, 0x02, 0x15, 0x01, 0x26, 0xff, 0x03, 0x19, 0x01, 0x2a, 0xff, 0x03, 0x81, 0x60, 0xc0, 0x05, 
    0x01, 0x09, 0x80, 0xa1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x09, 0x81, 0x09, 0x82, 0x09, 0x83, 
    0x09, 0xa9, 0x81, 0x02, 0x95, 0x01, 0x75, 0x04, 0x81, 0x03, 0xc0, 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x05, 0x09, 0x01, 
    0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x95, 0x08, 0x75, 0x01, 0x81, 0x02, 0x05, 0x01, 0x16, 
    0x01, 0xf8, 0x26, 0xff, 0x07, 0x75, 0x0c, 0x95, 0x02, 0x09, 0x30, 0x09, 0x31, 0x81, 0x06, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 
    0x95, 0x01, 0x09, 0x38, 0x81, 0x06, 0x95, 0x01, 0x05, 0x0c, 0x0a, 0x38, 0x02, 0x81, 0x06, 0xc0, 0xc0, 0x05, 0x0d, 0x09, 0x05, 
    0xa1, 0x01, 0x85, 0x06, 0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, 0x09, 0x42, 0x09, 0x47, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x25, 
    0x05, 0x09, 0x38, 0x75, 0x06, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x46, 0x26, 0x02, 0x35, 0x00, 0x26, 0xf4, 0x02, 0x75, 0x0c, 
    0x55, 0x0e, 0x65, 0x11, 0x09, 0x30, 0x81, 0x02, 0x46, 0xcc, 0x01, 0x26, 0x78, 0x02, 0x09, 0x31, 0x81, 0x02, 0xc0, 0x05, 0x0d, 
    0x09, 0x22, 0xa1, 0x00, 0x09, 0x42, 0x09, 0x47, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x25, 0x05, 0x09, 0x38, 0x75, 0x06, 0x95, 
    0x01, 0x81, 0x02, 0x05, 0x01, 0x46, 0x26, 0x02, 0x35, 0x00, 0x26, 0xf4, 0x02, 0x75, 0x0c, 0x55, 0x0e, 0x65, 0x11, 0x09, 0x30, 
    0x81, 0x02, 0x46, 0xcc, 0x01, 0x26, 0x78, 0x02, 0x09, 0x31, 0x81, 0x02, 0xc0, 0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, 0x09, 0x42, 
    0x09, 0x47, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x25, 0x05, 0x09, 0x38, 0x75, 0x06, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x46, 
    0x26, 0x02, 0x35, 0x00, 0x26, 0xf4, 0x02, 0x75, 0x0c, 0x55, 0x0e, 0x65, 0x11, 0x09, 0x30, 0x81, 0x02, 0x46, 0xcc, 0x01, 0x26, 
    0x78, 0x02, 0x09, 0x31, 0x81, 0x02, 0xc0, 0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, 0x09, 0x42, 0x09, 0x47, 0x75, 0x01, 0x95, 0x02, 
    0x81, 0x02, 0x25, 0x05, 0x09, 0x38, 0x75, 0x06, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x46, 0x26, 0x02, 0x35, 0x00, 0x26, 0xf4, 
    0x02, 0x75, 0x0c, 0x55, 0x0e, 0x65, 0x11, 0x09, 0x30, 0x81, 0x02, 0x46, 0xcc, 0x01, 0x26, 0x78, 0x02, 0x09, 0x31, 0x81, 0x02, 
    0xc0, 0x05, 0x0d, 0x25, 0x01, 0x75, 0x01, 0x09, 0x57, 0xb1, 0x02, 0x26, 0xff, 0x7f, 0x75, 0x0f, 0x09, 0xa1, 0xb1, 0x02, 0x55, 
    0x0c, 0x66, 0x01, 0x10, 0x47, 0xff, 0xff, 0x00, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00, 0x75, 0x10, 0x95, 0x01, 0x09, 0x56, 0x81, 
    0x02, 0x05, 0x09, 0x09, 0x01, 0x25, 0x01, 0x95, 0x01, 0x75, 0x01, 0x81, 0x02, 0x95, 0x07, 0x81, 0x01, 0xc0
};

/* NVS から動的ロードする descriptor バッファ(M2 Step B で動的化)。
 * usb_hid_register_device は descriptor をコピーせずポインタ保持するため、
 * device 生存期間中ずっと有効な static/BSS に置く必要がある。
 * 起動時に settings_load() が h_set("map") を呼び、保存済 map をここへ復元する。 */
#define DESC_CAP 640   /* 任意機器 map 上限。roBa は 176B */
static uint8_t  g_desc[DESC_CAP];
static uint16_t g_desc_len;

/* NVS に Report Map が保存されているかで全分岐する中核フラグ。
 *   true  : 保存 map 有り。boot で USB HID を register・列挙し、notify を転送する
 *           (通常動作)。
 *   false : 保存 map 無し。USB HID を register せず、接続成立後に相手の Report Map
 *           を読んで NVS 保存 → reboot することで true へ移行する(map 取得フェーズ)。
 * settings handler h_set("map") が NVS から map を復元できた時のみ true になる。 */
static bool g_map_loaded;

/* 取得フェーズで相手の Report Map をチャンク連結する一時バッファ。
 * map_read_cb がチャンクを受けるたび total へ書き足し、終端で確定させて NVS 保存する。 */
static uint16_t g_map_acc_len;

/* descriptor が Report ID item を含むか(boot 時に g_desc を HID item walk して確定)。
 *   true  : multi-report descriptor。各 USB report は先頭に report ID を 1 byte 前置する
 *           (roBa は id 1/2/3 を持つのでこちら。従来と同一バイト列)。
 *   false : single-report descriptor。report ID byte を前置せず body をそのまま送る
 *           (前置すると 1 byte ずれて descriptor と不整合になるため)。
 * 単純な 0x85 バイト探索は data バイトに 0x85 が紛れて誤検出するため、正しい HID item
 * walk(prefix の bSize から data 長を求めて item 単位で進む)で判定する。 */
static bool g_uses_report_id;

/* g_desc(g_desc_len バイト)を HID item walk し、Report ID item の有無を返す。
 * short item: prefix の下位 2bit = bSize コード(0→0,1→1,2→2,3→4 byte の data が続く)。
 *   (prefix & 0xFC) == 0x84 が Report ID item(0x85=bSize1, 0x86=bSize2, 0x87=bSize4)。
 *   roBa は 0x85 を使うが、tag が一致すれば bSize 不問で検出する。
 * long item(prefix == 0xFE): 次バイトが data 長 → 全体は 3 + dataLen バイト(稀。skip)。
 * 全 walk を g_desc_len 範囲で境界チェックし、prefix/data がバッファ外に出る場合は安全に
 * 打ち切る(オーバーラン防止)。 */
static bool desc_uses_report_id(const uint8_t *desc, uint16_t len)
{
	static const uint8_t bsize_to_len[4] = { 0, 1, 2, 4 };
	uint16_t i = 0;

	while (i < len) {
		uint8_t prefix = desc[i];

		if (prefix == 0xFE) {
			/* long item: [prefix][dataLen][tag][data...]。dataLen バイトが
			 * 範囲内にあることを確認してから 3 + dataLen 進める。 */
			if ((uint32_t)i + 1 >= len) {
				break;
			}
			uint8_t data_len = desc[i + 1];

			i += (uint16_t)(3 + data_len);
			continue;
		}

		/* short item。Report ID item は tag(prefix & 0xFC)が 0x84。 */
		if ((prefix & 0xFC) == 0x84) {
			return true;
		}

		uint8_t data_len = bsize_to_len[prefix & 0x03];

		/* この item の data 部が範囲外なら破損とみなし打ち切る。 */
		if ((uint32_t)i + 1 + data_len > len) {
			break;
		}

		i += (uint16_t)(1 + data_len);
	}

	return false;
}

/* --- Report Map の NVS 永続 (settings) ---------------------------------- */

/* settings subtree / key。"bt/..." は BT スタック予約のため衝突回避に自前は
 * "br/..." 名前空間を使う。値は descriptor の生バイト列をそのまま保存し、長さは
 * settings backend が保持するため別途ヘッダは持たない。 */
#define MAP_SETTINGS_SUBTREE "br"
#define MAP_SETTINGS_KEY     "map"
#define MAP_SETTINGS_PATH    MAP_SETTINGS_SUBTREE "/" MAP_SETTINGS_KEY  /* "br/map" */

/* settings handler の set ルーチン。settings_load() が "br/map" を見つけると、
 * subtree "br" を剥がした残り key(="map")でここが呼ばれる。read_cb で g_desc へ
 * 生バイト列を読み込み、g_desc_len/g_map_loaded を確定する。
 * len は backend が保持する保存時の長さ。DESC_CAP を超える値は破損扱いで弾く。 */
static int map_settings_set(const char *name, size_t len,
			    settings_read_cb read_cb, void *cb_arg)
{
	const char *next;

	if (!settings_name_steq(name, MAP_SETTINGS_KEY, &next) || next) {
		return -ENOENT;
	}

	if (len == 0 || len > DESC_CAP) {
		printk("br/map: bad length %u (cap %u), ignoring\n",
		       (unsigned)len, DESC_CAP);
		return -EINVAL;
	}

	ssize_t rc = read_cb(cb_arg, g_desc, len);

	if (rc < 0 || (size_t)rc != len) {
		printk("br/map: read_cb failed (rc %d, len %u)\n",
		       (int)rc, (unsigned)len);
		return -EIO;
	}

	g_desc_len = (uint16_t)len;
	g_map_loaded = true;
	dbg("br/map: restored %u bytes from NVS\n", (unsigned)len);

	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(roba_map, MAP_SETTINGS_SUBTREE, NULL,
			       map_settings_set, NULL, NULL);

/* roBa mouse(id3, 9byte body)の相対 LE16 デルタを符号付き飽和加算で集約する。
 * dst = キュー内エントリの該当 2byte、inc = 新着 report の該当 2byte。
 * 既存値に新着を int16 として加算し、-32768..32767 にクランプして書き戻す。
 * sys_get/put_le16 でエンディアンを、(int16_t) で符号拡張を明示し手書きシフトを排除する。 */
static void merge_le24_sat(uint8_t *dst, const uint8_t *inc)
{
	uint32_t raw_cur = (uint32_t)sys_get_le24(dst);
	int16_t val1_cur = (int16_t)((raw_cur & 0x0FFF) << 4) >> 4;
	int16_t val2_cur = (int16_t)(((raw_cur >> 12) & 0x0FFF) << 4) >> 4;

	uint32_t raw_add = (uint32_t)sys_get_le24(inc);
	int16_t val1_add = ((int16_t)(raw_add & 0x0FFF) << 4) >> 4;
	int16_t val2_add = ((int16_t)((raw_add >> 12) & 0x0FFF) << 4) >> 4;

	int16_t val1_sum = CLAMP(val1_cur + val1_add, -2048, 2048);
	int16_t val2_sum = CLAMP(val2_cur + val2_add, -2048, 2048);

	uint32_t val_sum = (uint32_t)(val1_sum & 0x0FFF) | ((uint32_t)(val2_sum & 0x0FFF) << 12); 
	sys_put_le24(val_sum, dst);
}

static void merge_8_sat(uint8_t *dst, const uint8_t *inc)
{
	int8_t cur = (int8_t)dst[0];
	int8_t add = (int8_t)inc[0];
	int16_t sum = CLAMP(cur + add, -128, 128);

	dst[0] = (int8_t)sum;
}

/* hid_lock 保持下で呼ぶこと。EP が空いていればキューから 1 本 pop して送る。
 * 全 report は byte 透過で離散キューに入っているので、種類で分岐せず素直に drain する。
 * 送信に成功したら ep_in_flight=true にし、完了は int_in_ready が拾って次の 1 本をキックする。 */
static void hid_pump(void)
{
	if (ep_in_flight) {
		return;
	}

	if (q_head == q_tail) {
		return;
	}

	struct hid_item *it = &hid_q[q_tail];

	if (hid_int_ep_write(hid_dev, it->buf, it->len, NULL) == 0) {
		ep_in_flight = true;
		q_tail = (q_tail + 1) % HID_Q_LEN;
	}
	/* -EAGAIN(理論上 ep_in_flight=false では起きにくい)時は保持し、
	 * 次の int_in_ready で再試行する。 */
}

/* IN EP 送信完了コールバック(USB スレッド/ISR 文脈)。次の 1 本をキックする。 */
static void roba_hid_in_ready(const struct device *dev)
{
	ARG_UNUSED(dev);

	k_spinlock_key_t key = k_spin_lock(&hid_lock);

	ep_in_flight = false;
	hid_pump();

	k_spin_unlock(&hid_lock, key);
}

static const struct hid_ops roba_hid_ops = {
	.int_in_ready = roba_hid_in_ready,
};

static void hids_on_ready(struct k_work *work);
static K_WORK_DEFINE(hids_ready_work, hids_on_ready);


#if defined(CONFIG_ROBA_INJECT)
/* ============================================================================
 * PC-driven keystroke injection (CDC console RX -> USB HID keyboard).
 * The host writes ASCII bytes to the dongle's CDC serial port; this thread maps
 * each byte to a USB HID keyboard report (report id 1, roBa's 8-byte kbd body)
 * and taps it. Lets a PC drive REAL keystrokes through the dongle, which the
 * host sees as a genuine USB keyboard (so secure fields that ignore injected
 * software input still accept it). Default-off; bridge unaffected when disabled.
 *   printable [0-9A-Za-z] -> that character
 *   '\n' / '\r'           -> Enter
 *   0x08 / 0x7F           -> Backspace
 * Other bytes are ignored. */

/* enqueue a raw USB HID report ([report_id] + body) into the shared serializer. */
static void inject_enqueue(const uint8_t *rep, uint8_t len)
{
	k_spinlock_key_t key = k_spin_lock(&hid_lock);
	uint8_t next = (q_head + 1) % HID_Q_LEN;

	if (next != q_tail) {          /* drop if full (won't happen at our slow rate) */
		hid_q[q_head].len = len;
		memcpy(hid_q[q_head].buf, rep, len);
		q_head = next;
		hid_pump();
	}
	k_spin_unlock(&hid_lock, key);
}

/* press + release one keyboard usage (report id 1 + modifier + single keycode). */
static void inject_kbd_tap(uint8_t modifier, uint8_t usage)
{
	uint8_t press[9]   = { 1, modifier, 0, usage, 0, 0, 0, 0, 0 };
	uint8_t release[9] = { 1, 0, 0, 0, 0, 0, 0, 0, 0 };

	inject_enqueue(press, sizeof(press));
	k_msleep(7);
	inject_enqueue(release, sizeof(release));
	k_msleep(7);
}

/* real HID mouse left-click at the current cursor position (report id 3, roBa mouse
 * layout: buttons + X/Y/wheel/pan LE16 = 9-byte body, zero movement). Genuine HID
 * input, so it focuses/activates even elevated windows that block synthetic clicks. */
static void inject_mouse_click(void)
{
	uint8_t press[10]   = { 3, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };  /* left button down */
	uint8_t release[10] = { 3, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 };  /* release */

	inject_enqueue(press, sizeof(press));
	k_msleep(40);
	inject_enqueue(release, sizeof(release));
	k_msleep(40);
}

/* ASCII -> (modifier, HID usage id). returns false for unsupported chars. */
static bool inject_ascii_to_hid(char c, uint8_t *mod, uint8_t *usage)
{
	*mod = 0;
	if (c >= 'a' && c <= 'z') { *usage = 0x04 + (uint8_t)(c - 'a'); return true; }
	if (c >= 'A' && c <= 'Z') { *mod = 0x02; *usage = 0x04 + (uint8_t)(c - 'A'); return true; }
	if (c >= '1' && c <= '9') { *usage = 0x1E + (uint8_t)(c - '1'); return true; }
	if (c == '0')             { *usage = 0x27; return true; }
	/* US-layout printable symbols (mod 0x02 = Left Shift) */
	switch (c) {
	case ' ':  *usage = 0x2C; return true;
	case '!':  *mod = 0x02; *usage = 0x1E; return true;
	case '@':  *mod = 0x02; *usage = 0x1F; return true;
	case '#':  *mod = 0x02; *usage = 0x20; return true;
	case '$':  *mod = 0x02; *usage = 0x21; return true;
	case '%':  *mod = 0x02; *usage = 0x22; return true;
	case '^':  *mod = 0x02; *usage = 0x23; return true;
	case '&':  *mod = 0x02; *usage = 0x24; return true;
	case '*':  *mod = 0x02; *usage = 0x25; return true;
	case '(':  *mod = 0x02; *usage = 0x26; return true;
	case ')':  *mod = 0x02; *usage = 0x27; return true;
	case '-':  *usage = 0x2D; return true;
	case '_':  *mod = 0x02; *usage = 0x2D; return true;
	case '=':  *usage = 0x2E; return true;
	case '+':  *mod = 0x02; *usage = 0x2E; return true;
	case '[':  *usage = 0x2F; return true;
	case '{':  *mod = 0x02; *usage = 0x2F; return true;
	case ']':  *usage = 0x30; return true;
	case '}':  *mod = 0x02; *usage = 0x30; return true;
	case '\\': *usage = 0x31; return true;
	case '|':  *mod = 0x02; *usage = 0x31; return true;
	case ';':  *usage = 0x33; return true;
	case ':':  *mod = 0x02; *usage = 0x33; return true;
	case '\'': *usage = 0x34; return true;
	case '"':  *mod = 0x02; *usage = 0x34; return true;
	case '`':  *usage = 0x35; return true;
	case '~':  *mod = 0x02; *usage = 0x35; return true;
	case ',':  *usage = 0x36; return true;
	case '<':  *mod = 0x02; *usage = 0x36; return true;
	case '.':  *usage = 0x37; return true;
	case '>':  *mod = 0x02; *usage = 0x37; return true;
	case '/':  *usage = 0x38; return true;
	case '?':  *mod = 0x02; *usage = 0x38; return true;
	default:   return false;
	}
}

static void inject_byte(uint8_t b)
{
	uint8_t mod, usage;

	/* only inject once the USB HID keyboard is registered/enumerated. */
	if (!g_map_loaded || !hid_dev) {
		return;
	}

	if (b == 0x01) {
		inject_mouse_click();              /* SOH = real HID mouse left-click */
	} else if (b == '\n' || b == '\r') {
		inject_kbd_tap(0, 0x28);            /* Enter */
	} else if (b == 0x08 || b == 0x7F) {
		inject_kbd_tap(0, 0x2A);            /* Backspace */
	} else {
		if (inject_ascii_to_hid((char)b, &mod, &usage)) {
			inject_kbd_tap(mod, usage);
		}
	}
}

static void inject_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	const struct device *con = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	unsigned char ch;

	if (!device_is_ready(con)) {
		printk("inject: console uart not ready\n");
		return;
	}

	while (1) {
		if (uart_poll_in(con, &ch) == 0) {
			inject_byte(ch);
		} else {
			k_msleep(2);
		}
	}
}

K_THREAD_DEFINE(inject_tid, 2048, inject_thread_fn, NULL, NULL, NULL, 7, 0, 0);
#endif /* CONFIG_ROBA_INJECT */


/* --- bond 管理 / 相手固定 ------------------------------------------------ */

/* bt_foreach_bond の user_data。bonded 件数を数えるだけ。 */
struct bond_scan_ctx {
	uint8_t count;
};

static void bond_scan_cb(const struct bt_bond_info *info, void *user_data)
{
	struct bond_scan_ctx *ctx = user_data;

	ARG_UNUSED(info);
	ctx->count++;
}

/* boot 時に bond 有無を確認し、pairing_mode を確定して bondable を連動させる。
 *   bond 有り → pairing_mode=false / 非 bondable(新規 bond を拒否し bonded のみ使う)
 *   bond 無し → pairing_mode=true  / bondable(新規 bond を受け入れる) */
static void bond_init_state(void)
{
	struct bond_scan_ctx ctx = { .count = 0 };

	bt_foreach_bond(BT_ID_DEFAULT, bond_scan_cb, &ctx);

	if (ctx.count > 0) {
		pairing_mode = false;
		dbg("bond found (%u). non-bondable, bonded peer only\n", ctx.count);
	} else {
		pairing_mode = true;
		dbg("no bond. entering pairing mode\n");
	}

	bt_set_bondable(pairing_mode);
}

/* スキャンを張り直す。フィルタは常に HIDS UUID(0x1812) のみで、pairing_mode には
 * 依存しない(「bonded 相手のみ使う」は bondable ゲートで担保する)。
 * 既に scan 中の場合に備え bt_scan_stop() を呼んでから start する。 */
static void scan_restart(void)
{
	int err;

	(void)bt_scan_stop();

	dbg("scan_restart: pairing_mode=%d\n", pairing_mode);

	err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);
	if (err) {
		printk("Scanning failed to start (err %d)\n", err);
	}
}

static void scan_filter_match(struct bt_scan_device_info *device_info,
			      struct bt_scan_filter_match *filter_match,
			      bool connectable)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (!filter_match->uuid.match ||
	    (filter_match->uuid.count != 1)) {

		dbg("Invalid device connected\n");

		return;
	}

	const struct bt_uuid *uuid = filter_match->uuid.uuid[0];

	bt_addr_le_to_str(device_info->recv_info->addr, addr, sizeof(addr));

	dbg("Filters matched on UUID 0x%04x.\nAddress: %s connectable: %s\n",
	    BT_UUID_16(uuid)->val,
	    addr, connectable ? "yes" : "no");
}

static void scan_connecting_error(struct bt_scan_device_info *device_info)
{
	dbg("Connecting failed\n");
}

static void scan_connecting(struct bt_scan_device_info *device_info,
			    struct bt_conn *conn)
{
	default_conn = bt_conn_ref(conn);
}
/** .. include_startingpoint_scan_rst */
static void scan_filter_no_match(struct bt_scan_device_info *device_info,
				 bool connectable)
{
	int err;
	struct bt_conn *conn = NULL;
	char addr[BT_ADDR_LE_STR_LEN];

	/* スキャンで見えた connectable 機器を可視化（roBa が見えてるか診断用） */
	if (connectable) {
		bt_addr_le_to_str(device_info->recv_info->addr, addr, sizeof(addr));
		dbg("scan(no-match): %s rssi %d\n", addr,
		    device_info->recv_info->rssi);
	}

	if (device_info->recv_info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
		bt_addr_le_to_str(device_info->recv_info->addr, addr,
				  sizeof(addr));
		dbg("Direct advertising received from %s\n", addr);
		bt_scan_stop();

		err = bt_conn_le_create(device_info->recv_info->addr,
					BT_CONN_LE_CREATE_CONN,
					device_info->conn_param, &conn);

		if (!err) {
			default_conn = bt_conn_ref(conn);
			bt_conn_unref(conn);
		}
	}
}
/** .. include_endpoint_scan_rst */
BT_SCAN_CB_INIT(scan_cb, scan_filter_match, scan_filter_no_match,
		scan_connecting_error, scan_connecting);

static void discovery_completed_cb(struct bt_gatt_dm *dm,
				   void *context)
{
	int err;

	dbg("The discovery procedure succeeded\n");

	IF_ENABLED(CONFIG_ROBA_DBG, (bt_gatt_dm_data_print(dm)));

	err = bt_hogp_handles_assign(dm, &hogp);
	if (err) {
		dbg("Could not init HIDS client object, error: %d\n", err);
	}

	err = bt_gatt_dm_data_release(dm);
	if (err) {
		dbg("Could not release the discovery data, error "
		    "code: %d\n", err);
	}
}

static void discovery_service_not_found_cb(struct bt_conn *conn,
					   void *context)
{
	dbg("The service could not be found during the discovery\n");
}

static void discovery_error_found_cb(struct bt_conn *conn,
				     int err,
				     void *context)
{
	dbg("The discovery procedure failed with %d\n", err);
}

static const struct bt_gatt_dm_cb discovery_cb = {
	.completed = discovery_completed_cb,
	.service_not_found = discovery_service_not_found_cb,
	.error_found = discovery_error_found_cb,
};

static void gatt_discover(struct bt_conn *conn)
{
	int err;

	if (conn != default_conn) {
		return;
	}

	err = bt_gatt_dm_start(conn, BT_UUID_HIDS, &discovery_cb, NULL);
	if (err) {
		dbg("could not start the discovery procedure, error "
		    "code: %d\n", err);
	}
}

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	int err;
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	if (conn_err) {
		dbg("Failed to connect to %s, 0x%02x %s\n", addr, conn_err,
		    bt_hci_err_to_str(conn_err));
		if (conn == default_conn) {
			bt_conn_unref(default_conn);
			default_conn = NULL;

			scan_restart();
		}

		return;
	}

	dbg("Connected: %s\n", addr);

	/* 相手固定はアドレス照合でなく bondable ゲートで担保する(pairing_mode=false の間は
	 * 非 bondable なので非 bonded peer は新規ペアリングできず security 失敗で自然に切れる)。
	 * よってここでは接続した HIDS peer をそのまま security 確立へ進める(central_hids 挙動)。 */

	/* scan の conn_param で既に低遅延要求しているが、roBa/コントローラが別 interval を
	 * 維持/希望した場合に備え、接続確立後に明示的に低遅延を再要求する(保険)。central
	 * なので即 LL connection update を発行する。戻り値は無視。 */
	(void)bt_conn_le_param_update(conn, &fast_conn_param);

	/* 2M PHY を明示要求してエアタイムを半減させ、レポートあたりの伝送遅延を詰める。
	 * 既定 1M を 2M に上げると同一ペイロードが半分の時間で飛ぶ。SoftDevice
	 * Controller は 2M 対応。結果は le_phy_updated で確認。戻り値は無視。 */
	(void)bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);

	err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		dbg("Failed to set security: %d\n", err);

		gatt_discover(conn);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	dbg("Disconnected: %s, reason 0x%02x %s\n", addr, reason, bt_hci_err_to_str(reason));

	if (bt_hogp_assign_check(&hogp)) {
		dbg("HIDS client active - releasing");
		bt_hogp_release(&hogp);
	}

	if (default_conn != conn) {
		return;
	}

	bt_conn_unref(default_conn);
	default_conn = NULL;

	/* 未接続表示へ。bond 有り=ゆっくり点滅(再接続待ち)、bond 無し=速い点滅(新規受付)。 */
	led_set_state(pairing_mode ? LED_STATE_PAIRING : LED_STATE_SCANNING);

	scan_restart();
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	if (!err) {
		dbg("Security changed: %s level %u\n", addr, level);
	} else {
		/* 失敗してもここで unpair はしない(一時的 RF 失敗で有効 bond を消さない)。
		 * 非 bonded peer は bondable ゲートにより新規ペアリングできず、ここで失敗 →
		 * 自然に切れて再スキャンへ戻る。bond を消すのは bond クリアボタンのみ。 */
		dbg("Security failed: %s level %u err %d %s\n", addr, level, err,
		    bt_security_err_to_str(err));
	}

	if (err == BT_SECURITY_ERR_SUCCESS && level >= BT_SECURITY_L2) {
		/* L2 到達 = security 成功。接続済み LED へ。新規 bond が成立した場合は
		 * pairing_mode を抜けて非 bondable に切り替え、以後 bonded 相手のみ使う。 */
		led_set_state(LED_STATE_CONNECTED);

		if (pairing_mode) {
			pairing_mode = false;
			bt_set_bondable(false);
			dbg("new bond established -> non-bondable\n");
		}
	}

	gatt_discover(conn);
}

/* roBa からの connection parameter 更新要求を捌く。roBa は L2CAP で 15ms/latency30 等の
 * 「遅い」要求を送ってくるため、それを拒否して connected() で握った 7.5ms/latency0 を死守する。
 * fast_conn_param は interval_min=max=6(7.5ms)/latency=0。要求が latency>0 もしくは
 * interval_max>6 なら遅い要求とみなして拒否(return false)、それ以外は受理する。 */
static bool roba_le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	ARG_UNUSED(conn);

	if (param->latency > 0 || param->interval_max > 6) {
		dbg("param req rejected (slow): interval_max=%u latency=%u\n",
		    param->interval_max, param->latency);
		return false;
	}

	dbg("param req accepted (fast): interval_max=%u latency=%u\n",
	    param->interval_max, param->latency);
	return true;
}

/* 実際に確定した connection interval を確認する(診断用、CONFIG_ROBA_DBG 時のみ出力)。
 * interval は x1.25ms 単位。期待値は 6-12(7.5-15ms)。 */
static void roba_le_param_updated(struct bt_conn *conn, uint16_t interval,
				  uint16_t latency, uint16_t timeout)
{
	dbg("conn param updated: interval=%u (x1.25ms) latency=%u timeout=%u\n",
	    interval, latency, timeout);

	/* 保険: 何らかの理由で遅いパラメータが着地したら 7.5ms/latency0 へ引き戻す。
	 * 再発行すると LL_CONNECTION_UPDATE_IND で interval=6/latency=0 に着地し、再度
	 * 本 cb が呼ばれるが、その時は条件 false なので再発行しない(最大1回で収束)。 */
	if (interval > 6 || latency > 0) {
		dbg("reasserting fast conn param (was interval=%u latency=%u)\n",
		    interval, latency);
		bt_conn_le_param_update(conn, &fast_conn_param);
	}
}

/* 確定した PHY を確認する(診断用、CONFIG_ROBA_DBG 時のみ出力)。tx/rx=2 が 2M PHY。
 * BT_GAP_LE_PHY_1M=1 / BT_GAP_LE_PHY_2M=2。 */
static void roba_le_phy_updated(struct bt_conn *conn,
				struct bt_conn_le_phy_info *param)
{
	ARG_UNUSED(conn);
	dbg("PHY updated: tx=%u rx=%u\n", param->tx_phy, param->rx_phy);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected         = connected,
	.disconnected      = disconnected,
	.security_changed  = security_changed,
	.le_param_req      = roba_le_param_req,
	.le_param_updated  = roba_le_param_updated,
	.le_phy_updated    = roba_le_phy_updated
};

static void scan_init(void)
{
	int err;

	struct bt_scan_init_param scan_init = {
		.connect_if_match = 1,
		.scan_param = NULL,
		.conn_param = &fast_conn_param
	};

	bt_scan_init(&scan_init);
	bt_scan_cb_register(&scan_cb);

	err = bt_scan_filter_add(BT_SCAN_FILTER_TYPE_UUID, BT_UUID_HIDS);
	if (err) {
		printk("Scanning filters cannot be set (err %d)\n", err);

		return;
	}

	err = bt_scan_filter_enable(BT_SCAN_UUID_FILTER, false);
	if (err) {
		printk("Filters cannot be turned on (err %d)\n", err);
	}
}

static uint8_t hogp_notify_cb(struct bt_hogp *hogp,
			     struct bt_hogp_rep_info *rep,
			     uint8_t err,
			     const uint8_t *data)
{
	uint8_t rep_id = bt_hogp_rep_id(rep);
	size_t size = bt_hogp_rep_size(rep);
	size_t i;

	if (!data || !hid_dev) {
		return BT_GATT_ITER_STOP;
	}

	/* map 取得フェーズ(g_map_loaded==false)では USB HID が未登録なので転送しない。
	 * subscribe 自体は hids_on_ready で張る場合があるため、ここで一律無視する。 */
	if (!g_map_loaded) {
		return BT_GATT_ITER_CONTINUE;
	}

	/* 汎用転送: report の種類(id)で分岐せず、全 input report(kbd/mouse/consumer/
	 * その他)を同一経路で byte 透過のまま離散キューへ積む。マウスもここで離散
	 * report として扱う(累積で「最新へ丸める」最適化は撤去)。
	 * g_uses_report_id==true  : [rep_id] + body(従来の id 前置と同一バイト列)。
	 * g_uses_report_id==false : ID byte を前置せず body のみ。 */
	dbg("Notification, id: %u, size: %u, data:", rep_id, (unsigned)size);
	for (i = 0; i < size; ++i) {
		dbg(" 0x%x", data[i]);
	}
	dbg("\n");

	size_t prefix = g_uses_report_id ? 1 : 0;
	size_t total = size + prefix;

	/* roBa mouse(id3, 9byte: buttons + X/Y/wheel/pan の LE16 相対)だけは離散転送せず
	 * 相対デルタを累積する。prefix==1(report-id 前置あり)を含めた既知シグネチャで一意特定し、
	 * 非該当(他機器/構成変化で size!=9 等)は従来の離散 append へ自動フォールバックする。 */
	bool is_roba_mouse = (prefix == 1) && (rep_id == 5) && (size == 6); /* Modified for iClever BK08 KB */

	/* buf を超える report は truncate せず drop する(descriptor との整合を壊さない
	 * ための安全弁。通常の HID report は数十 byte 以内なので発生しないはず)。 */
	if (total > sizeof(hid_q[0].buf)) {
		dbg("report too large (%u > %u), dropping\n",
		    (unsigned)total, (unsigned)sizeof(hid_q[0].buf));
		return BT_GATT_ITER_CONTINUE;
	}

	k_spinlock_key_t key = k_spin_lock(&hid_lock);

	/* id3 マウスは「キュー内の未送信 id3 エントリ」へマージ加算して集約する。
	 * 探索範囲は [q_tail, q_head)。hid_pump() は hid_int_ep_write 成功時に即 q_tail を
	 * 進めるため、EP 送信中(in-flight)のエントリは既にこの範囲の外にある = 誤マージしない。
	 * これにより id3 はキュー内に常に最大1本に畳まれ(最初の一致で打ち切ってよい)、
	 * マウス由来のキュー溢れが原理的に消える。FIFO 順序維持のため既存位置で in-place 更新し、
	 * head へは移動しない。未送信 id3 が無ければ下の通常 append(新規1本目)へフォールスルー。 */
	if (is_roba_mouse) {
		for (uint8_t i = q_tail; i != q_head; i = (i + 1) % HID_Q_LEN) {
			if (hid_q[i].len == 7 && hid_q[i].buf[0] == 5) {
				hid_q[i].buf[1] = data[0];           /* buttons: 最新で上書き */
				merge_le24_sat(&hid_q[i].buf[2], &data[1]);  /* X, Y */
				merge_8_sat(&hid_q[i].buf[5], &data[4]); /* wheel */
				merge_8_sat(&hid_q[i].buf[6], &data[5]); /* pan */

				hid_pump();
				k_spin_unlock(&hid_lock, key);
				return BT_GATT_ITER_CONTINUE;
			}
		}
		/* 未送信 id3 無し: 下の通常 append へ落ちて新規1本を積む。 */
	}

	uint8_t next = (q_head + 1) % HID_Q_LEN;

	if (next == q_tail) {
		/* 満杯。捨てる対象を「種類」で決め打ちせず、いま届いた report と同じ
		 * report-id の最古を退避する(=溢れさせている当人に自分の分を捨てさせる)。
		 * これで高頻度ストリーム(マウス等)は自分だけ間引かれ、低頻度ストリーム
		 * (キーボード等)の report は巻き込まれない。report-id の一致比較のみで、
		 * id の意味(これはマウス等)は解釈しないため byte 透過/任意機器性は保つ。
		 * 同 id が無い(または report-id 無し機器: prefix==0)の時だけ、従来どおり
		 * 全体の最古を捨てる。 */
		bool evicted = false;

		if (prefix) {
			for (uint8_t i = q_tail; i != q_head;
			     i = (i + 1) % HID_Q_LEN) {
				if (hid_q[i].buf[0] == rep_id) {
					/* slot i を抜く。順序を保つため q_tail..i-1 を
					 * 1 つ後ろ(新しい側)へ詰めてから q_tail を進める。 */
					uint8_t j = i;

					while (j != q_tail) {
						uint8_t p = (j + HID_Q_LEN - 1) %
							    HID_Q_LEN;

						hid_q[j] = hid_q[p];
						j = p;
					}
					q_tail = (q_tail + 1) % HID_Q_LEN;
					evicted = true;
					break;
				}
			}
		}

		if (!evicted) {
			q_tail = (q_tail + 1) % HID_Q_LEN;
		}

#if defined(CONFIG_ROBA_QSTATS)
		q_drops++;
#endif
	}

	hid_q[q_head].len = (uint8_t)total;
	if (prefix) {
		hid_q[q_head].buf[0] = rep_id;
	}
	memcpy(&hid_q[q_head].buf[prefix], data, size);
	q_head = next;

#if defined(CONFIG_ROBA_QSTATS)
	{
		uint8_t depth = (uint8_t)((q_head + HID_Q_LEN - q_tail) %
					  HID_Q_LEN);

		if (depth > q_hwm) {
			q_hwm = depth;
		}
	}
#endif

	hid_pump();

	k_spin_unlock(&hid_lock, key);

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t hogp_boot_mouse_report(struct bt_hogp *hogp,
				     struct bt_hogp_rep_info *rep,
				     uint8_t err,
				     const uint8_t *data)
{
	uint8_t size = bt_hogp_rep_size(rep);
	uint8_t i;

	if (!data) {
		return BT_GATT_ITER_STOP;
	}
	dbg("Notification, mouse boot, size: %u, data:", size);
	for (i = 0; i < size; ++i) {
		dbg(" 0x%x", data[i]);
	}
	dbg("\n");
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t hogp_boot_kbd_report(struct bt_hogp *hogp,
				   struct bt_hogp_rep_info *rep,
				   uint8_t err,
				   const uint8_t *data)
{
	uint8_t size = bt_hogp_rep_size(rep);
	uint8_t i;

	if (!data) {
		return BT_GATT_ITER_STOP;
	}
	dbg("Notification, keyboard boot, size: %u, data:", size);
	for (i = 0; i < size; ++i) {
		dbg(" 0x%x", data[i]);
	}
	dbg("\n");
	return BT_GATT_ITER_CONTINUE;
}

static void hogp_ready_cb(struct bt_hogp *hogp)
{
	k_work_submit(&hids_ready_work);
}

#if defined(CONFIG_ROBA_DBG)
/* HID Report Map(USB HID descriptor 相当の生バイト列)を 16 進ダンプする。
 * OSS で記述子を再導出したい時のための診断機能。CONFIG_ROBA_DBG 有効時のみ実行。
 * NCS 2.9.3 の bt_hogp_map_cb は戻り値 void / data==NULL が終端(またはエラー)。
 * report map が 1 PDU に収まらない場合に備え、データを受け取るたびに
 * offset を進めて bt_hogp_map_read を再発行し、全体を読み切る。 */
static void hogp_map_read_cb(struct bt_hogp *hogp, uint8_t err,
			     const uint8_t *data, size_t size, size_t offset)
{
	if (err) {
		printk("MAP read err %u (offset %u)\n", err, (unsigned)offset);
		return;
	}
	if (!data || size == 0) {
		printk("MAP read done (total %u bytes)\n", (unsigned)offset);
		return;
	}

	printk("MAP chunk offset=%u size=%u:", (unsigned)offset, (unsigned)size);
	for (size_t i = 0; i < size; i++) {
		printk(" %02x", data[i]);
	}
	printk("\n");

	int rc = bt_hogp_map_read(hogp, hogp_map_read_cb, offset + size,
				  K_FOREVER);
	if (rc) {
		printk("bt_hogp_map_read continue err %d (offset %u)\n",
		       rc, (unsigned)(offset + size));
	}
}
#endif /* CONFIG_ROBA_DBG */

/* 非対応機器(map が DESC_CAP 超 / 読み取り失敗)を LED2 で一時表示する。
 * reboot はせずその場で停止表示するだけ(暴走しない)。LED ステートマシンは
 * LED1 のみ駆動するため LED2 を直接握っても衝突しない。 */
static void led_error_flash(void)
{
	led_raw(LED2_PIN, true);
}

/* 取得フェーズ(g_map_loaded==false)の本番 map 読み出し callback。
 * 相手の Report Map を g_desc へチャンク連結し、終端で確定する:
 *   - total > DESC_CAP : 非対応。保存せず LED2 エラー表示。reboot しない。
 *   - 0 < total <= CAP : g_desc/g_desc_len を確定 → "br/map" へ save(戻り値 0
 *                        =commit 成功)を確認 → sys_reboot(COLD)。
 * reboot 後は settings_load() が h_set で復元し g_map_loaded=true → HID 列挙へ。
 * NCS 2.9.3 の bt_hogp_map_cb は戻り値 void / err!=0 or (data==NULL || size==0)
 * が終端。1 PDU に収まらない場合は offset を進めて再発行し全体を読み切る。 */
static void hogp_map_capture_cb(struct bt_hogp *hogp, uint8_t err,
				const uint8_t *data, size_t size, size_t offset)
{
	if (err) {
		printk("map capture: read err %u (offset %u)\n",
		       err, (unsigned)offset);
		g_map_acc_len = 0;
		led_error_flash();
		return;
	}

	if (!data || size == 0) {
		/* 終端。連結済み総長を確定。 */
		uint16_t total = g_map_acc_len;

		if (total == 0) {
			printk("map capture: empty report map, ignoring\n");
			led_error_flash();
			return;
		}

		dbg("map capture: total %u bytes\n", (unsigned)total);

		g_desc_len = total;

		int rc = settings_save_one(MAP_SETTINGS_PATH, g_desc, total);

		if (rc) {
			printk("map capture: settings_save_one failed (%d)\n", rc);
			led_error_flash();
			return;
		}

		dbg("map capture: saved to %s, rebooting\n", MAP_SETTINGS_PATH);
		sys_reboot(SYS_REBOOT_COLD);
		/* NORETURN */
	}

	/* チャンク受信。CAP 超過は非対応として弾く(保存も reboot もしない)。 */
	if (offset + size > DESC_CAP) {
		printk("unsupported device: report map too large (%u > %u)\n",
		       (unsigned)(offset + size), DESC_CAP);
		g_map_acc_len = 0;
		led_error_flash();
		return;
	}

	memcpy(&g_desc[offset], data, size);
	g_map_acc_len = (uint16_t)(offset + size);

	int rc = bt_hogp_map_read(hogp, hogp_map_capture_cb, offset + size,
				  K_FOREVER);
	if (rc) {
		printk("map capture: continue read err %d (offset %u)\n",
		       rc, (unsigned)(offset + size));
		g_map_acc_len = 0;
		led_error_flash();
	}
}

static void hids_on_ready(struct k_work *work)
{
	int err;
	struct bt_hogp_rep_info *rep = NULL;

	dbg("HIDS is ready to work\n");

	if (!g_map_loaded) {
		/* 保存 map 無し: 取得フェーズ。相手の Report Map を読み切って NVS 保存し
		 * reboot する(完了は hogp_map_capture_cb)。保存 → reboot で抜けるので、
		 * この一時起動では report subscribe はせず map 読み出しだけ行って return する
		 * (どのみち USB HID 未登録 + g_map_loaded==false で notify はゲートされる)。 */
		dbg("no stored map: capturing report map\n");
		g_map_acc_len = 0;
		int crc = bt_hogp_map_read(&hogp, hogp_map_capture_cb, 0,
					   K_FOREVER);
		if (crc) {
			printk("map capture: start read err %d\n", crc);
			led_error_flash();
		}
		return;
	}

#if defined(CONFIG_ROBA_DBG)
	/* 通常動作(保存 map 有り)時の診断: roBa の HID Report Map を 1 回だけ読んで
	 * 16 進ダンプする。subscribe / 転送ロジックには影響しない。 */
	printk("=== reading HID report map ===\n");
	int mrc = bt_hogp_map_read(&hogp, hogp_map_read_cb, 0, K_FOREVER);
	if (mrc) {
		printk("bt_hogp_map_read start err %d\n", mrc);
	}
#endif /* CONFIG_ROBA_DBG */

	/* Do not subscribe rep_id 6 `Digitizer` for iClever BK08 KB. */
	while (NULL != (rep = bt_hogp_rep_next(&hogp, rep))) {
		if ((bt_hogp_rep_type(rep) == 
		    BT_HIDS_REPORT_TYPE_INPUT)) {
			if (bt_hogp_rep_id(rep) != 6) {
				dbg("Subscribe to report id: %u\n",
				    bt_hogp_rep_id(rep));
				err = bt_hogp_rep_subscribe(&hogp, rep,
								   hogp_notify_cb);
				if (err) {
					dbg("Subscribe error (%d)\n", err);
				}
			}
		}
	}
	if (hogp.rep_boot.kbd_inp) {
		dbg("Subscribe to boot keyboard report\n");
		err = bt_hogp_rep_subscribe(&hogp,
						   hogp.rep_boot.kbd_inp,
						   hogp_boot_kbd_report);
		if (err) {
			dbg("Subscribe error (%d)\n", err);
		}
	}
	if (hogp.rep_boot.mouse_inp) {
		dbg("Subscribe to boot mouse report\n");
		err = bt_hogp_rep_subscribe(&hogp,
						   hogp.rep_boot.mouse_inp,
						   hogp_boot_mouse_report);
		if (err) {
			dbg("Subscribe error (%d)\n", err);
		}
	}
}

static void hogp_prep_fail_cb(struct bt_hogp *hogp, int err)
{
	printk("ERROR: HIDS client preparation failed!\n");
}

static void hogp_pm_update_cb(struct bt_hogp *hogp)
{
	dbg("Protocol mode updated: %s\n",
	    bt_hogp_pm_get(hogp) == BT_HIDS_PM_BOOT ?
	    "BOOT" : "REPORT");
}

/* HIDS client initialization parameters */
static const struct bt_hogp_init_params hogp_init_params = {
	.ready_cb      = hogp_ready_cb,
	.prep_error_cb = hogp_prep_fail_cb,
	.pm_update_cb  = hogp_pm_update_cb
};


/* 3 秒長押し到達後、reboot をボタン解放まで遅延するためのフラグ。
 * 同一ボタン(P1.6=sw0)が Nordic ブートローダの DFU 突入ボタンを兼ねるため、
 * 押下中に reset するとブートローダが「ボタン押下中」を検知して DFU に落ちる。
 * よって work では reboot せずこのフラグを立て、button_handler の release で reboot する。 */
static volatile bool bond_clear_reboot_pending;

/* bond クリアボタン(P1.6 長押し 3 秒)。
 * 押下で k_work_delayable を 3 秒後発火で予約し、3 秒未満で離したらキャンセルする。
 * 3 秒到達で発火 → bond 全消去 + 保存 map 削除 → reboot 予約フラグを立てる。誤操作防止
 * のため短押しは無効。発火は system workqueue 文脈で走るため bt_unpair / settings API を
 * 安全に呼べる。
 * reboot 自体はここでは行わず、ボタンが離されたとき(button_handler)に実行する。これは
 * 同一ボタンがブートローダの DFU 突入ボタンを兼ねており、押下中 reset すると DFU モードへ
 * 落ちてしまうため。
 * reboot 後の通常起動は「bond 無し・map 無し」を検出し、HID 非列挙 + pairing mode
 * (bondable, 速い点滅)へ自然に入る。よってここでは scan 再開や LED 更新はせず、
 * クリーンな初期化を reboot に委ねる。 */
static void bond_clear_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	dbg("bond clear (long press 3s) -> unpair all + delete map; reboot on release\n");

	if (default_conn) {
		(void)bt_conn_disconnect(default_conn,
					 BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}

	int err = bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);

	if (err) {
		dbg("bt_unpair failed (err %d)\n", err);
	}

	err = settings_delete(MAP_SETTINGS_PATH);
	if (err) {
		dbg("settings_delete(%s) failed (err %d)\n",
		    MAP_SETTINGS_PATH, err);
	}

	/* reboot はボタン解放まで遅延(押下中 reset = ブートローダ DFU 突入を回避)。
	 * LED2 を点灯して「もう離してよい」ことを示す(LED1 状態機械とは独立)。 */
	bond_clear_reboot_pending = true;
	led_raw(LED2_PIN, true);
}

static K_WORK_DELAYABLE_DEFINE(bond_clear_work, bond_clear_work_fn);

static void button_handler(uint32_t button_state, uint32_t has_changed)
{
	uint32_t changed_pressed = button_state & has_changed;
	uint32_t changed_released = (~button_state) & has_changed;

	/* 押下: 3 秒後発火を予約。 */
	if (changed_pressed & KEY_BOND_CLEAR_MASK) {
		k_work_reschedule(&bond_clear_work, K_MSEC(BOND_CLEAR_HOLD_MS));
	}

	/* 離したとき:
	 *  - reboot 予約フラグが立っていれば、ここで初めて cold reboot する。押下中に
	 *    reset するとブートローダが DFU 突入ボタン押下と誤検知するため、解放を待つ。
	 *  - 立っていなければ 3 秒未満の短押し → 予約をキャンセル(=何もしない)。
	 *    3 秒到達後は work 発火済みで cancel は no-op になる。 */
	if (changed_released & KEY_BOND_CLEAR_MASK) {
		if (bond_clear_reboot_pending) {
			sys_reboot(SYS_REBOOT_COLD);
		} else {
			k_work_cancel_delayable(&bond_clear_work);
		}
	}
}


static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	dbg("Pairing completed: %s, bonded: %d\n", addr, bonded);
}


static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	dbg("Pairing failed conn: %s, reason %d %s\n", addr, reason,
	    bt_security_err_to_str(reason));
}

/* IO capability=NoInputNoOutput(passkey UI なし)。LESC + Just Works で自動受理される
 * ため、認証 UI 系 cb(passkey_display/confirm, cancel)は持たない。よって
 * bt_conn_auth_cb(対話的認証 cb)は登録せず、pairing 結果通知のみ info cb で受ける。 */
static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed
};


int main(void)
{
	int err;

	/* 1. LED ピン(LED1=P0.6 / LED2=P0.8)を output で確保(消灯=HIGH で開始)。
	 *    CX-40 の LED は active-low(LOW=点灯)。GPIO_ACTIVE_LOW フラグは付けない
	 *    (=論理/raw が一致する)ため、点灯は raw LOW 駆動で確実に行う。
	 *    LED ステートマシン(led_set_state / led_timer)はこの led_gpio を直 raw 駆動する。 */
	led_gpio = DEVICE_DT_GET(DT_NODELABEL(gpio0));

	if (device_is_ready(led_gpio)) {
		gpio_pin_configure(led_gpio, LED1_PIN, GPIO_OUTPUT_HIGH); /* active-low: HIGH=消灯 */
		gpio_pin_configure(led_gpio, LED2_PIN, GPIO_OUTPUT_HIGH); /* active-low: HIGH=消灯 */
	}

	/* 2. BT を先に初期化(USB より前。CONFIG_BT_SETTINGS 有効 + USB を先に enable
	 *    すると bt_enable() が MPSL/clock 取り合いで deadlock するため、MPSL に
	 *    先に clock を初期化させて取り合いを回避する)。 */
	dbg("[dbg] pre hogp_init\n");
	bt_hogp_init(&hogp, &hogp_init_params);

	dbg("[dbg] pre auth_cb\n");
	err = bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);
	if (err) {
		printk("Failed to register authorization info callbacks.\n");
		return 0;
	}

	dbg("[dbg] pre bt_enable\n");
	err = bt_enable(NULL);
	dbg("[dbg] bt_enable ret %d\n", err);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return 0;
	}

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		settings_load();
	}

	/* 3. settings_load 後に bond 有無を確認して相手固定状態を確定し、初期 LED 状態を張る。
	 *    bond 有り → 再接続待ち(ゆっくり点滅)、bond 無し → 新規受付(速い点滅)。 */
	bond_init_state();
	led_set_state(pairing_mode ? LED_STATE_PAIRING : LED_STATE_SCANNING);

	/* 4. USB HID device を登録(usb_enable より前に行う)。
	 *    settings_load() 後なので g_map_loaded は確定済み。これで全分岐する:
	 *      g_map_loaded==true  : NVS 復元 map を g_desc に持っているので、それを
	 *                            そのまま register して HID を列挙する(通常動作)。
	 *      g_map_loaded==false : map 未保存。usb_hid_register_device を呼ばず、
	 *                            USB は CDC console のみ(HID 非列挙の placeholder)。
	 *                            接続成立後に hids_on_ready が map を読んで保存し
	 *                            reboot することで true 側へ移行する。 */
	hid_dev = device_get_binding("HID_0");

	if (!hid_dev) {
		printk("Cannot get USB HID Device (HID_0)\n");
	} else if (g_map_loaded) {
		/* register 前に descriptor を HID item walk し、report ID を使う機器か
		 * 判定する。これで notify 転送時の ID 前置有無が決まる(multi-report=前置、
		 * single-report=body のみ)。roBa は id 1/2/3 を持つので true になる。 */
		g_uses_report_id = desc_uses_report_id(g_desc, g_desc_len);
		dbg("report id: %s\n", g_uses_report_id ? "yes" : "no");

		/* usb_hid_register_device はこのポインタを保持する。g_desc は device
		 * 生存期間中ずっと有効な BSS なので NVS 復元値をそのまま渡してよい。 */
		usb_hid_register_device(hid_dev, g_desc, g_desc_len,
					&roba_hid_ops);

		err = usb_hid_init(hid_dev);
		if (err) {
			printk("usb_hid_init failed (err %d)\n", err);
		}
	} else {
		dbg("no stored map: USB HID not registered (CDC console only)\n");
	}

	/* 5. ここで初めて USB を上げる(BT は既に up)。HID 登録時は CDC + HID composite、
	 *    未登録時は CDC console のみ。INITIALIZE_AT_BOOT で既に有効なら -EALREADY、無害。 */
	(void)usb_enable(NULL);

	/* DTR(ホストのポート open)は待たない。短い固定 sleep だけ置いて即 scan へ。
	 * PC に挿しただけで遅延なく動く。boot 直後ログを確実に見たい場合は
	 * CONFIG_ROBA_DBG を有効にして取得する。 */
	k_msleep(100);

	dbg("Bluetooth initialized (BT-first order)\n");

#if defined(CONFIG_ROBA_QSTATS)
	k_timer_start(&qstats_timer, K_SECONDS(2), K_SECONDS(2));
#endif

	scan_init();

	dbg("[dbg] pre dk_buttons\n");
	err = dk_buttons_init(button_handler);
	if (err) {
		printk("Failed to initialize buttons (err %d)\n", err);
		return 0;
	}

	dbg("[dbg] pre scan_start\n");
	err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);
	if (err) {
		printk("Scanning failed to start (err %d)\n", err);
		return 0;
	}

	dbg("Scanning successfully started\n");

	/* BLE/USB は別スレッドで動くので main はここで寝てよい。 */
	while (1) {
		k_sleep(K_FOREVER);
	}
	return 0; /* 到達しない */
}
