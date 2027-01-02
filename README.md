# zmk-detent-encoder

[🇯🇵 日本語版 README はこちら (README_ja.md)](README_ja.md)

A **detent-locked quadrature rotary encoder sensor driver** for **ZMK Firmware (v0.4 / Zephyr 4.1)**, designed specifically to give DIY wireless mice, trackballs, and keyboards crisp, zero-miss 1-detent-per-tick scrolling—even on mechanical mouse wheel encoders (e.g., TTC Gold / TTC Green 12-pulse / 24-detent).

---

## Why not `alps,ec11` or `gpio-qdec`?

- **`alps,ec11` (ZMK built-in)**: Temporarily disables GPIO interrupts on every edge until the sensor callback / BLE HID work finishes. On half-step mouse wheel encoders (2 transitions per physical detent), this frequently drops the 2nd transition, leading to missed notches, phase drift, or sudden 2-notch coalesced jumps.
- **`gpio-qdec` / `nordic,nrf-qdec` (Zephyr built-in)**: `gpio-qdec` in Zephyr 4.1 has a known reverse first-tick drop on wake, and `nordic,nrf-qdec` buffers at a fixed `REPORTPER_40` period which introduces noticeable latency for crisp single-notch scrolling.

### How `zmk-detent-encoder` solves it

1. **Zero idle overhead**: While stationary, the driver waits purely on GPIO edge interrupts (no active polling timer, preserving Li-Po battery life).
2. **High-rate active sampling (default 2 kHz / 500 µs)**: On the first edge, it switches to an ultra-lightweight timer ISR that samples A/B pins continuously, completely decoupled from BLE/HID transmission via a work queue. After `idle-timeout-ms` (default 50 ms) of inactivity, it stops the timer and returns to IRQ sleep.
3. **Detent-locked state machine**:
   - **`half-step` (default, 2 transitions/detent)**: Auto-detects the encoder's rest detent parity (`{00, 11}` or `{01, 10}`) at boot—or pins it explicitly via `rest-states = "same"` / `"opposite"` so even powering on mid-detent recovers cleanly on the first valley—and emits **exactly 1 detent tick** only upon landing on the opposite physical detent. Partial turns that return to the original notch and contact bounce never trigger false or double ticks.
   - **`full-step` (4 transitions/detent)**: Supports standard keyboard EC11 encoders (e.g., 20 pulses / 20 detents) by emitting only upon completing a full 4-state cycle back to the rest detent.
4. **Standard Zephyr Sensor API**: Drop-in replacement for `alps,ec11`. Works seamlessly with ZMK `zmk,keymap-sensors`, `&inc_dec_kp`, `&msc`, and custom sensor behaviors.

---

## Installation

### 1. Add to `config/west.yml`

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

### 2. Configure in your `.overlay`

Example for a **12-pulse / 24-detent mouse wheel encoder** (e.g., TTC Gold / TTC Green):

```dts
/ {
    left_encoder: encoder_left {
        compatible = "zmk,detent-encoder";
        a-gpios = <&xiao_d 1 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>; // Omit GPIO_PULL_UP if using external pull-ups
        b-gpios = <&xiao_d 2 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        detents = <24>;
        mode = "half-step";
        rest-states = "same"; // Optional: pins {00, 11} rest detents (recommended for TTC Gold/Green)
        status = "okay";
    };

    sensors: sensors {
        compatible = "zmk,keymap-sensors";
        sensors = <&left_encoder>;
        triggers-per-rotation = <24>;
    };
};
```

Example for a **standard full-step keyboard EC11** (e.g., 20 pulses / 20 detents):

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

### 3. Update `.conf`

Disable `CONFIG_EC11` if you replaced all `alps,ec11` nodes. `CONFIG_ZMK_DETENT_ENCODER` and `CONFIG_SENSOR` are enabled automatically whenever a `zmk,detent-encoder` node has `status = "okay"`.

```kconfig
# CONFIG_EC11=y
```

---

## Devicetree Properties

| Property | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `a-gpios` | phandle-array | *(required)* | Channel A GPIO |
| `b-gpios` | phandle-array | *(required)* | Channel B GPIO |
| `detents` | int | `24` | Physical detents per full 360° rotation (match `triggers-per-rotation`) |
| `mode` | string | `"half-step"` | `"half-step"` (2 transitions/detent) or `"full-step"` (4 transitions/detent) |
| `rest-states` | string | `"auto"` | `"auto"` (boot-time detection), `"same"` (`{00, 11}` fixed), or `"opposite"` (`{01, 10}` fixed). Pinning prevents phase inversion if powered on mid-detent |
| `poll-interval-us` | int | `500` | Active sampling interval in microseconds while rotating (min `100`) |
| `idle-timeout-ms` | int | `50` | Inactivity timeout (ms) before stopping the timer and returning to IRQ sleep |

---

## License

MIT License — see [LICENSE](LICENSE).
