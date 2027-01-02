# zmk-detent-encoder

[🇺🇸 English README is available here (README.md)](README.md)

**ZMK Firmware (v0.4 / Zephyr 4.1)** 向けの **デテント同期クアドラチャ・ロータリーエンコーダドライバ** です。  
TTC Gold / TTC Green などのマウス用メカニカルエンコーダ（12 パルス / 24 デテント）でも、**空振り・途中戻り誤発火・2 ピッチまとめ出しのない「1 カチッ＝正確に 1 カウント」** を低消費電力で実現します。

---

## なぜ `alps,ec11` や `gpio-qdec` ではなく本モジュールを使うのか？

- **`alps,ec11`（ZMK 標準）**: エッジ割り込みが入るたびに BLE/HID の処理が終わるまで GPIO 割り込みを一時停止するため、1 デテント＝2 遷移のマウス用エンコーダでは 2 遷移目の取りこぼし・空振り・位相ズレによる 2 ピッチまとめ出しが起きやすい構造です。
- **`gpio-qdec` / `nordic,nrf-qdec`（Zephyr 標準）**: Zephyr 4.1 の `gpio-qdec` にはアイドル復帰時の逆回転 1 ノッチ目欠落バグがあり、`nordic,nrf-qdec` は `REPORTPER_40` 固定で遅延が大きく 1 ノッチ精密操作に向きません。

### `zmk-detent-encoder` の仕組み

1. **待機時の消費電力増ほぼゼロ**: 静止中はタイマーを完全停止し、GPIO エッジ割り込み待ちのみで待機します。
2. **回転中のみ 2 kHz（500µs）高速サンプリング**: 動き始めた瞬間だけ軽量なタイマー ISR で A/B 相を途切れなく読み取り、BLE/HID 送信はワークキューに完全分離します。操作が止まって `idle-timeout-ms`（初期値 50ms）経過すると自動で割り込み待機へ戻ります。
3. **デテント同期ステートマシン**:
   - **`half-step`（初期値・2 遷移 / デテント）**: 起動時に静止状態ペア（`{00, 11}` または `{01, 10}`）を自動判別—または `rest-states = "same"` / `"opposite"` で明示固定（電源投入時に偶然デテントの山に止まっていても最初の谷で自動同期）—し、**反対側の物理デテントへ着地した瞬間だけ正確に 1 ノッチ発火**します。1 ピッチ未到達での途中戻りや接点バウンスによる二重発火を構造上排除します。
   - **`full-step`（4 遷移 / デテント）**: キーボード定番の Alps EC11（20 パルス / 20 デテント等）にも対応。
4. **標準 Zephyr Sensor API 準拠**: `alps,ec11` からの差し替えだけで、ZMK 標準の `zmk,keymap-sensors`・`&inc_dec_kp`・`&msc`・カスタムスクロールビヘイビアとそのまま連携します。

---

## 導入方法

### 1. `config/west.yml` にモジュールを追加

```yaml
manifest:
  remotes:
    - name: zmkfirmware
      url-base: https://github.com/zmkfirmware
    - name: hrhmshdm
      url-base: https://github.com/hrhmshdm
  projects:
    - name: zmk
      remote: zmkfirmware
      revision: main
      import: app/west.yml
    - name: zmk-detent-encoder
      remote: hrhmshdm
      revision: main
  self:
    path: config
```

### 2. `.overlay` を設定

**マウス用エンコーダ（12 パルス / 24 デテント：TTC Gold / TTC Green 等）の例**:

```dts
/ {
    left_encoder: encoder_left {
        compatible = "zmk,detent-encoder";
        a-gpios = <&xiao_d 1 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>; // 外部プルアップ使用時は GPIO_PULL_UP を外す
        b-gpios = <&xiao_d 2 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        detents = <24>;
        mode = "half-step";
        rest-states = "same"; // 任意：{00, 11} 固定（TTC Gold / Green 推奨。山起動でも位相ズレなし）
        status = "okay";
    };

    sensors: sensors {
        compatible = "zmk,keymap-sensors";
        sensors = <&left_encoder>;
        triggers-per-rotation = <24>;
    };
};
```

**キーボード用フルステップ EC11（20 パルス / 20 デテント等）の例**:

```dts
    left_encoder: encoder_left {
        compatible = "zmk,detent-encoder";
        a-gpios = <&gpio0 24 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        b-gpios = <&gpio0 25 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        detents = <20>;
        mode = "full-step";
        status = "okay";
    };
```

### 3. `.conf` の更新

`alps,ec11` を使わない場合は `CONFIG_EC11` を無効化します。`CONFIG_ZMK_DETENT_ENCODER` と `CONFIG_SENSOR` は `.overlay` に `zmk,detent-encoder` ノードがあれば自動で有効化されます。

```kconfig
# CONFIG_EC11=y
```

---

## Devicetree プロパティ一覧

| プロパティ | 型 | 初期値 | 説明 |
| :--- | :--- | :--- | :--- |
| `a-gpios` | phandle-array | *（必須）* | A 相 GPIO |
| `b-gpios` | phandle-array | *（必須）* | B 相 GPIO |
| `detents` | int | `24` | 1 回転（360°）あたりの物理デテント数（`triggers-per-rotation` と一致させる） |
| `mode` | string | `"half-step"` | `"half-step"`（2 遷移/デテント）または `"full-step"`（4 遷移/デテント） |
| `rest-states` | string | `"auto"` | `"auto"`（起動時自動判別）、`"same"`（`{00, 11}` 固定）、`"opposite"`（`{01, 10}` 固定）。固定すると山起動時の位相ズレを防止 |
| `poll-interval-us` | int | `500` | 回転中のサンプリング周期 (µs、最小 `100`) |
| `idle-timeout-ms` | int | `50` | 静止後にタイマーを止めて割り込み待機へ戻るまでの時間 (ms) |

---

## ライセンス

MIT License — 詳細は [LICENSE](LICENSE) を参照してください。
