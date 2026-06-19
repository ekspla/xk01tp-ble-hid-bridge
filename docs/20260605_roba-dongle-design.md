# roBa ドングル化 (CX-40) 設計・実装計画

- 作成: 2026-06-05
- 対象 repo: `hirosatosou/zmk-config-roBa` (fork of `kumamuk-git/zmk-config-roBa`) ※路線 C では roBa 側は無改造
- 関連 memory: `project-roba-zmk-dongle`
- **採用路線: C（Logi 式 透過ブリッジ ドングル）— 2026-06-05 本人決定**
- ステータス: **路線 C 実現性スパイク中**

---

## ★路線決定 (2026-06-05)

設計議論の結果、**路線 C: Logi 式「透過ブリッジ」ドングル**を採用。

- **目的**: 「複数機を行き来」+「メインで最高に快適(無線・即接続・安定)」の**両立**。これを完全に満たすのは C のみ。
- **方式**: roBa は**通常構成のまま**(右=central, トラックボール native, BLE 5プロファイル維持)。**CX-40 に ZMK ではなく nRF Connect SDK (NCS) で「BLE-HID(HOGP) → USB-HID 透過ブリッジ」ファームを自作**。
- **仕組み**: ブリッジ=BLE HOGP central(roBa の標準 BLE HID にホストとして接続) + USB HID device(PC に keyboard+mouse として生える)。roBa から見るとドングルは「1個の BLE ホスト=1プロファイル」。`&bt BT_SEL` でドングル経由 / 直 BLE を**混在切替** = Logi Easy-Switch 同等。
- **理由**: Logi がドングルと BLE を混ぜられるのは「1物体 + レシーバは透過ホスト + 独自RF」だから。roBa を分割のまま同じ事をするには、ドングルを split-central(親玉)ではなく**透過ホスト**にすればよい。
- **トレードオフ**: turnkey 前例なし=開拓 DIY（非 ZMK 自作ファーム）。report descriptor 透過が技術的ヤマ。

### ボツ路線（記録）
- **A: 通常 roBa マルチホスト**（ドングル無し・今すぐ可）。メイン USB-C 直結 or BLE + 他 BLE 5台切替。"無線で最高品質"はケーブル頼み。→ C の保険／将来併用可。
- **B: ZMK split-central ドングル**（下記 Phase 1-4 が該当）。メイン特化だが全部ドングル経由・スマホ単体直結不可・トラックボール input-split 改造要。→ **C 用にパーク**（C が頓挫したら復活候補。`nrf52840dongle_nrf52840` 流用可の調査結果は有効）。

---

## 路線 C 実装計画（de-risking）

### Spike 0 — 実現性裏取り（researcher 完了 2026-06-05）
**判定 = 条件付き GO。** 部品は全て NCS に存在し、central(HOGP host)+USB HID 同時動作は Nordic 公式 **nRF Desktop dongle** が実証済み。透過の turnkey 前例は無し(本人読み通り)。
- **採用方式 = 「superset 固定 descriptor + report ID マッピング」**(透過動的方式ではない)。理由: roBa の report 構成(keyboard/pointer/consumer)は既知固定なので未知 descriptor 対応は不要。動的透過は「USB enumerate より前に BLE 接続必須=roBa 未接続でドングルだけ挿すと descriptor 未確定」という順序問題を抱える。superset なら roBa 接続有無に関係なく enumerate でき体感安定。nRF Desktop 実証パターン。
- **`bt_hogp` は Report Map を解釈しない**(raw bytes + report ID 単位通知を渡すだけ)→ 自前で report 整合を取る前提。
- **DFU 確定**: `nrfutil pkg generate --sd-req=0x00` → DFU(nRF Connect Programmer GUI 可)。**NCS アプリは自前 controller を持つのでプリロード s140 は無視**。board target は通常版 `nrf52840dongle/nrf52840`(bootloader 温存 partition)、`bare` 変種は使わない。
- **★M1 bonding は順風(2026-06-05 実コード確認)**: `hirosatosou/zmk-config-roBa` に passkey/BT_SMP 設定ゼロ = ZMK デフォルト **Just Works**。画面無しドングル(NoInputNoOutput)で bond 可、**roBa 側 config 変更不要の見込み**。
- 残リスク2点: (1) report ID/bit layout の取り違え→OS 誤認識(実機 Report Map ダンプで対策)、(2) LESC/SMP 設定不足(ドングル側 `CONFIG_BT_SMP=y`+SC only+bond NVS 永続化)。
- NCS バージョン: 2.8.x / 2.9.x 系が無難(着手時に最新 LTS 再確認)。

### マイルストーン（researcher M0-M7、go/no-go は M1）
| # | 内容 | リスク |
|---|---|---|
| **M0** | CX-40 に最小 Zephyr/NCS app を DFU、USB enumerate & CDC ログ確認 | 低(手順確定) |
| **M1** | `central_hids` で roBa に**接続・bond・Report Map 取得** ← **最短 go/no-go** | 中(passkey は順風)|
| M2 | input report 購読 → ログに打鍵が出る | 低〜中 |
| M3 | USB HID keyboard 単体 enumerate(BLE 無関係) | 低 |
| M4 | keyboard のみ BLE→USB 結合(roBa 打鍵が PC に出る) | 中(report ID マッピング) |
| M5 | mouse(pointer/トラックボール)追加 | 中 |
| M6 | consumer 追加 → composite 完成 | 低〜中 |
| M7 | bond 永続化 / 再接続 / `&bt BT_SEL` 切替の実運用確認 | 中 |

### 前提・運用メモ（路線 C）
- **toolchain 要**: NCS は ZMK と違い GitHub Actions turnkey でない。**nRF Connect for Desktop(本人 DL 済)の Toolchain Manager + nRF Connect VS Code 拡張**でローカル west build が標準。
- 実装は implementer に委譲(Secretary 直は docs のみ)。build/flash は hirosato.sou(短いステップ+確認ポイント付きで)。
- ブリッジ firmware は新規 repo/ディレクトリ(`projects/roBa-dongle/firmware/` 等)を想定。roBa 本体 repo は無改造。

---

## ↓↓↓ 以下は路線 B（ZMK split-central dongle）用。C 採用によりパーク。将来 B 復帰時の資産として残置。 ↓↓↓


## ゴール

roBa を 3ピース構成に再編する。

- **ドングル (Raytac MDBT50Q-CX-40) = 新 central** → PC に USB-C で素の USB HID キーボードとして生える
- **roBa_R / roBa_L = どちらも peripheral**(現状は R が central)
- トラックボール(R 側 PMW3610)入力は R peripheral → ドングル central へ BLE split 転送

## 現状 config の確定事実(2026-06-05 実コード確認済み)

| 項目 | 現状 |
|---|---|
| 基板 | 両半とも `seeeduino_xiao_ble` (XIAO nRF52840) |
| split role | `roBa_R` = central (`CONFIG_ZMK_SPLIT_ROLE_CENTRAL=y` in `Kconfig.defconfig`), `roBa_L` = peripheral |
| matrix | 4 rows × 11 cols。L = col 0–5、R = col 6–10 (R overlay で `col-offset=6`) |
| トラックボール | PMW3610 @ SPI0、R 側物理搭載。driver = `kumamuk-git/zmk-pmw3610-driver` (main) |
| pointing | `CONFIG_ZMK_POINTING=y`(新スタック)、`trackball_listener` は **R overlay に直書き** |
| keymap | `config/roBa.keymap` が `&trackball { automouse-layer=<4>; scroll-layers=<5>; };` と **実センサノードを直接参照** |
| ZMK | `zmkfirmware/zmk` の `v0.3-branch`(Zephyr `v3.5.0+zmk-fixes`) |
| Studio | `CONFIG_ZMK_STUDIO=y`(現状 R 側=central に在る) |
| build.yaml | R / L / settings_reset の3ターゲットのみ。dongle 構成なし |

## 主要ゲート(調査+自己検証で確定)

### ゲート1: board 自作はほぼ不要 — `nrf52840dongle_nrf52840` を流用 【2026-06-05 改訂】
- 当初「CX-40 専用 board を HWMv1 で自作必須」と評価したが、**訂正**。
- ZMK の Zephyr fork `v3.5.0+zmk-fixes` に **`boards/arm/nrf52840dongle_nrf52840`(Nordic 標準 nRF52840 Dongle = PCA10059)が存在**。
  USB CDC ACM(`cdc_acm_uart`)内蔵 / `usb_device` `usb_cdc` `ble` supported / `zephyr,code-partition = &slot0_partition`。
- CX-40 の bootloader 構成(fukumi マニュアル確定: **Nordic Open Bootloader + s140 SoftDevice 7.2.0 + DFU**)は
  この標準 nRF52840 Dongle と同方式。**CX-40 = 中身は標準 nRF52840 USB ドングル**。
- → **board ターゲットに `nrf52840dongle_nrf52840` をそのまま使う**(LED/ボタン pin が CX-40 と違っても dongle 用途では非致命)。
  HWMv1 board 一式の手書きは不要。
- 旧評価で「CX-40 専用 board(HWMv2)はコピペ不可」は事実だが、そもそも CX-40 専用 board を作る必要がない。
- (RX 用 rschenk module は不要。)
- **残るリスクは board ではなく「partition/DFU 書き込みで ZMK app が実際に boot & USB enumerate するか」**(Phase 1 で実機検証)。
  `nrf52840dongle_nrf52840` は bootloader 同居用 partition table を持つ(dts に "Two partition tables available")ので、
  Open Bootloader 互換 layout を選ぶ点が要確認。焼きは ZMK Actions の `zmk.hex` を nRF Connect Programmer で DFU。

### ゲート2: 焼き方は実機の bootloader 次第 【要 Phase 0 確認】
- memory には「open bootloader プリロード」。Raytac の "Open Bootloader" には2系統あり、
  これで **board.cmake の flash runner と partition layout が変わる**:
  - **(A) Adafruit nRF52 UF2 bootloader** → ダブルタップ reset で USB マスストレージが生える → `.uf2` を D&D。
    ZMK 的に楽。board は `CONFIG_BUILD_OUTPUT_UF2=y` + Adafruit 用 flash partition。
  - **(B) Nordic Open Bootloader (USB DFU)** → `nrfutil`(nRF Util)で `.zip` を DFU 書き込み。
    Zephyr docs の CX-40 手順はこちら。partition layout が異なる。
- **どちらかは実機を挿して観察するまで確定できない**(下記 Phase 0)。これが全体の前提ゲート。

### ゲート3: トラックボール転送は input-split 改造が必要 【確定・最大リスク】
- ZMK 公式に「pointing device on split peripheral」= `zmk,input-split` の正式手順あり。
- 現状 roBa は `trackball_listener` を R overlay に直書き(R=central 前提のローカル HID 化)。
  dongle 化では以下に分解:
  - **共有 dtsi**: `zmk,input-split` ノード + `status="disabled"` の listener(device=split)
  - **R peripheral overlay**: 実 `&trackball` 定義 + `&trackball_split { device=<&trackball>; }`
  - **dongle central overlay**: `&trackball_listener { status="okay"; }`
- **keymap の罠**: `&trackball`(実センサ)を keymap が直接参照 → central には実センサが無いので
  そのままだと central ビルドで undefined reference。`automouse-layer`/`scroll-layers` を
  listener 側 or input-processor へ移し替える必要。
- pmw3610 driver は Zephyr input subsystem ベースなので input-split が汎用転送できる**見込み**(未検証)。

## フェーズ分け実装計画(de-risking 優先)

リスクの高い要素を後ろに隔離し、各フェーズで実機検証してから次へ進む。

### Phase 0 — 実機 bootloader 判定 【ユーザー実機、最優先】
CX-40 を PC に挿して、どちらの bootloader か観察する。詳細手順は本ドキュメント末尾「Phase 0 実機手順」。
→ ゲート2 を確定。board.cmake / partition / 焼きコマンドがここで決まる。

### Phase 1 — CX-40 で ZMK が焼ける事を最小構成で証明
- board = **`nrf52840dongle_nrf52840`(既存、自作不要)**。最小の dongle shield(mock kscan + 1キー keymap + USB HID)を1本ビルド。
- ZMK Actions の **`zmk.hex`** を **nRF Connect Programmer の DFU** で書き込み → **USB HID キーボードとして enumerate** するまで。
- ここで確認: (a) Open Bootloader 互換 partition で boot するか、(b) USB 認識するか。roBa 本体から切り離して焼き経路だけ固める。
- bootloader モード = ボタン押しながら挿入(hirosato.sou 確認済 2026-06-05)。

### Phase 2 — 3ピース「キーのみ」(トラックボール無効)
- `roBa_dongle` shield 新規作成(mock kscan + `default_transform` コピー + physical-layout)。
- dongle 用 conf: `ZMK_SPLIT_ROLE_CENTRAL=y` / `ZMK_SPLIT_BLE_CENTRAL_PERIPHERALS=2` / `BT_MAX_CONN=7` /
  `ZMK_STUDIO=y` / battery proxy を dongle 側へ移設。
- build.yaml の R/L を `-DCONFIG_ZMK_SPLIT_ROLE_CENTRAL=n` で peripheral 化。
- 全デバイスに settings_reset → 本 firmware → ペアリング(順序固定、左→右)。
- **トラックボールは一旦無効**にして BLE split のキー入力だけ通す。

### Phase 3 — トラックボール input-split 追加(最大リスク、単独検証)
- `roBa.dtsi` に `zmk,input-split` + disabled listener を移設。
- `roBa_R.overlay` を `&trackball_split { device=<&trackball>; }` 化、ローカル listener 削除。
- dongle overlay で listener を okay 化。
- keymap の `&trackball { ... }` を listener/input-processor ベースへ書き換え。
- pmw3610 の peripheral 転送が実際に動くか実機確認。

### Phase 4 — 仕上げ
- automouse/scroll の挙動再現確認、Studio 動作確認(CX-40 + USB CDC で studio-rpc-usb-uart が効くか)。
- (将来)別 ZMK マクロパッドを 3つ目の peripheral として紐付け(`PERIPHERALS=3`, `BT_MAX_CONN` 増)。

## 想定ファイル変更(当たり)

- `boards/arm/<cx40-board>/` 新規一式(`.dts` / `_defconfig` / `.yaml` / `board.cmake` / `Kconfig*` / `-pinctrl.dtsi`)
- `boards/shields/roBa/roBa_dongle.overlay`(新規: mock kscan + transform + physical-layout + listener okay)
- `boards/shields/roBa/roBa_dongle.conf`(新規: central 用 Kconfig 群)
- `boards/shields/roBa/Kconfig.shield`(`SHIELD_ROBA_DONGLE` 追加)
- `boards/shields/roBa/Kconfig.defconfig`(dongle 分岐追加、R の central default を見直し)
- `boards/shields/roBa/roBa.dtsi`(input-split ノード + listener 移設)
- `boards/shields/roBa/roBa_R.overlay`(trackball を split 接続化)
- `boards/shields/roBa/roBa_R.conf`(central 専用設定を除去 or 上書き)
- `config/roBa.keymap`(`&trackball` 直接参照を listener/processor へ)
- `build.yaml`(dongle / peripheral 化 R,L / settings_reset×2)
- `config/west.yml`(CX-40 board を自作 in-repo なら追加 import 不要。pmw3610 はそのまま)

## 運用方針(Secretary オーケストレーション)

- 実コード(board files / shield / overlay / keymap / build.yaml)の編集は **feature branch を切って implementer に委譲**。
  Secretary 直編集は本 `docs/` のみ。
- GitHub Actions ビルド。各 Phase 完了ごとに Secretary が差分整形 → hirosato.sou がレビュー → merge。
- 焼き(物理)は hirosato.sou 実施。Secretary は手順とログ確認を担当。

## 未確定・要検証ポイント

1. CX-40 の実 bootloader(A/B) — **Phase 0 で確定**(最優先)
2. CX-40 board の正確な flash partition(bootloader に合わせる)
3. pmw3610 driver の peripheral 側 input-split 転送(Phase 3 実機)
4. 複数 peripheral の BLE slot 割当(ペアリング順依存と推測、実機固定で確認)
5. CX-40 + USB CDC で ZMK Studio(studio-rpc-usb-uart)が動くか

## 参照

- ZMK Dongle: https://zmk.dev/docs/development/hardware-integration/dongle
- ZMK Pointing (input-split): https://zmk.dev/docs/development/hardware-integration/pointing
- ZMK split config: https://zmk.dev/docs/config/split
- Zephyr CX-40 board (HWMv2, 参考のみ): https://docs.zephyrproject.org/latest/boards/raytac/mdbt50q_cx_40_dongle/doc/index.html
- beekeeb dongle 解説(日): https://blog.beekeeb.jp/zmk-dongle-support/
- rschenk/zmk-component-raytac-dongle (RX専用): https://github.com/rschenk/zmk-component-raytac-dongle
