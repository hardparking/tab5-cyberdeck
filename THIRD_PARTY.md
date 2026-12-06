# Third-party components

| Component | Source | License | Notes |
|---|---|---|---|
| `components/m5_tab5_component` | [M5Stack M5Tab5-Keyboard-UserDemo](https://github.com/m5stack/M5Tab5-Keyboard-UserDemo) | MIT | Tab5 BSP and LVGL port. Changes: `src/tools/m5tab5_tools_lvgl.cpp` removed from the build (unused, fails `-Werror=format` on IDF 5.4); multi-touch emulation in `lvgl_port_touch.cpp` disabled behind `M5TAB5_TOUCH_MULTI_EMULATION` (it double-toggled switches and auto-repeated clicks on long holds); DSI refresh-done callback made IRAM-safe in `lvgl_port_disp.cpp` so the screen keeps refreshing during flash writes; the PPA rotation in `lvgl_port_disp.cpp` only rotates the changed region (plus the previous refresh's, for the second frame buffer) instead of the whole frame, after a runtime check of the PPA's rotation direction, which stops DPI underruns (blue flashes, screen stuck on blue); the IO expander driver folder added to the public include dirs (speaker amp and headphone detect). |
| `components/m5_tab5_keyboard_component` | same | MIT | Tab5 Keyboard I2C driver, unmodified. |
| `components/md4c` | [mity/md4c](https://github.com/mity/md4c) 0.5.2 | MIT | Markdown parser, unmodified. |
| `components/minimp3` | [lieff/minimp3](https://github.com/lieff/minimp3) at `ea99364` | CC0 1.0 (public domain) | MP3 decoder, unmodified (`minimp3.c` is ours: the implementation unit, layer III only). |
| esp_codec_dev | [espressif/esp_codec_dev](https://components.espressif.com/components/espressif/esp_codec_dev) 1.5 via the component registry | Apache 2.0 | ES8388 codec driver and I2S data path. |
| `components/m5_tab5_component/src/drivers/imu_bmi270/m5tab5_bmi270_config.inl` | Bosch Sensortec BMI270 Sensor API, via [espressif/bmi270_sensor](https://components.espressif.com/components/espressif/bmi270_sensor) 0.1.1 (`firmware/bmi270_image.h`) | BSD-3-Clause | The 8 KB feature-engine configuration the BMI270 needs loaded into its internal RAM at init; unmodified bytes, identical to the copy bundled with M5Unified (`BMI270_config.inl`, MIT). |
| `components/libvterm` | [libvterm](https://www.leonerd.org.uk/code/libvterm/) 0.3.3 | MIT | Terminal emulation, unmodified. |
| JetBrains Mono (subset) | [Google Fonts](https://github.com/google/fonts/tree/main/ofl/jetbrainsmono) | SIL OFL 1.1 | `assets/fonts/OFL-JetBrainsMono.txt`; subset by `tools/subset_term_font.py` |
| LVGL 9.5 | [lvgl/lvgl](https://github.com/lvgl/lvgl) via the component registry | MIT | |
| Orbitron | [Google Fonts](https://github.com/google/fonts/tree/main/ofl/orbitron) | SIL OFL 1.1 | `assets/fonts/OFL-Orbitron.txt` |
| Share Tech Mono | [Google Fonts](https://github.com/google/fonts/tree/main/ofl/sharetechmono) | SIL OFL 1.1 | `assets/fonts/OFL-ShareTechMono.txt` |
| Material Design Icons (subset) | [Templarian/MaterialDesign](https://github.com/Templarian/MaterialDesign) | Pictogrammers Free License (icons Apache 2.0) | `assets/fonts/MDI_LICENSE`; subset built by `tools/subset_icons.sh` |
| `apps/app_mesh` | ported from the user's own prior project [hardparking/Tab5-Meshtastic](https://github.com/hardparking/Tab5-Meshtastic) | GPL-3.0 | The optional MESH app (Meshtastic BLE client): `mesh/`, `state/`, `ble/` layers and the backend glue adapted into DECK//OS's app/deck_hal conventions. |
| `components/meshtastic_protos/nanopb` | [nanopb](https://github.com/nanopb/nanopb) 0.4.9.1, via Tab5-Meshtastic | zlib | Vendored nanopb runtime (pb_encode/pb_decode/pb_common), unmodified. |
| `components/meshtastic_protos/proto` | generated with nanopb from [meshtastic/protobufs](https://github.com/meshtastic/protobufs), via Tab5-Meshtastic | GPL-3.0 | Generated Meshtastic protobuf C code (`meshtastic/*.pb.{c,h}`), unmodified. |

Keyboard protocol reference: [Tab5 Keyboard docs](https://docs.m5stack.com/en/tab5/Tab5_Keyboard)
and [M5Tab5-Keyboard-Internal-FW](https://github.com/m5stack/M5Tab5-Keyboard-Internal-FW).
