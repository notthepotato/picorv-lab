# PicoRV Lab

Practice RISC-V assembly on the **real Hazard3 RISC-V core** of a Raspberry Pi
Pico 2 W, from a Venus-style web page served by the Pico itself.

- **Mixed-architecture firmware.** Core 0 is an Arm Cortex-M33 running Wi-Fi,
  the web server and the debugger. Core 1 is switched to its Hazard3 RISC-V core
  at runtime and runs your program.
- **Sandboxed.** Your code runs in RISC-V user mode, and the PMP only lets it
  touch its own 64 KB. A bad pointer gives you an access fault with an
  explanation; it can't crash the Pico. If core 1 ever stops responding,
  core 0 resets and relaunches it.
- **Like Venus.** It has an editor with syntax highlighting, error markers and
  breakpoints. Assembling shows the address / machine code / basic code /
  source listing. You can Run, Step, Prev (back-step), Reset and Stop. There
  are register and memory views (both editable), a console, Venus-compatible
  ecalls, and a built-in Help tab with the full instruction and ecall reference.
- **Exercises.** 14 functions to write, from the larger of two numbers to sorting and calling a function pointer.
  **Check** runs yours with different arguments, and also catches saved registers or `sp` that aren't restored and
  writes past the end of an array.
- **Real hardware extras.** Cycle and instruction counts come from the
  Hazard3's own counters. All the bit-manipulation extensions
  (Zba/Zbb/Zbs/Zbkb) and atomics are supported. There are ecalls for
  `sleep_ms`, time, random numbers, the onboard LED and GPIO pins.

## Try it without a Pico

**[Open it in your browser](https://notthepotato.github.io/picorv-lab/)**, on a computer or a phone, or download
[`web/index.html`](web/index.html) and open the file. There's nothing to install, and it works offline.

On a phone, **Share → Add to Home Screen** makes it an app. After the first visit it also works with no internet.

It's the same page, with a simulator in place of the Pico: same instructions, ecalls, memory layout and error
messages. **Copy link** makes a link with your program in it, to send to someone or to your other device. The LED and the GPIO pins your program uses show up above it, and you can click an input pin to change it.
Every instruction is checked against QEMU. Only the cycle counts are estimates; for real ones you need the real core.

## What you need

- A Raspberry Pi **Pico 2 W** (an RP2350 with Wi-Fi).
- A way to build Pico SDK projects (Pico SDK **2.1.0 or newer**). There are two
  options:
  - **Windows / Linux / macOS:** VS Code with the official **Raspberry Pi Pico**
    extension. It downloads the SDK and toolchain for you.
  - **Linux command line:** `cmake`, `ninja` (or `make`), `arm-none-eabi-gcc` and a
    Pico SDK checkout with submodules.

You don't need a RISC-V compiler. The firmware is a normal Arm build, the small
RISC-V supervisor for core 1 comes pre-assembled in `src/rv_supervisor_blob.h`,
and your programs are assembled in the browser.

## 1. Wi-Fi settings

The Pico first tries your home Wi-Fi. If that fails, it starts its own hotspot.

Pick **one** way to give it your network:

- **Option A (recommended).** Copy `src/wifi_secrets.example.h` to
  `src/wifi_secrets.h` and fill it in. That file is git-ignored.
- **Option B.** Pass CMake options: `-DWIFI_SSID="MyWifi" -DWIFI_PASSWORD="..."`.
- **Option C.** Do nothing. It always uses the hotspot.

You can also change the hotspot name and password, the hostname, the default
run time limit and the allowed GPIO pins in `src/config.h`.

## 2. Build

### Windows (VS Code + Raspberry Pi Pico extension)

This also works the same way on Linux and macOS.

1. Install VS Code. Then install the **Raspberry Pi Pico** extension from the
   Extensions panel.
2. Open the Raspberry Pi Pico panel in the left sidebar, choose **Import Project**,
   and select this folder.
   - Pick an SDK version **2.1.0 or newer**. The newest is fine.
   - When asked, choose the board **pico2_w**, and an **Arm** toolchain (not RISC-V).
     The project forces the Arm platform anyway, because core 0 has to be Arm.
3. Click **Compile Project** (bottom status bar or the Pico panel).
4. Flash it. Hold **BOOTSEL** while plugging the Pico in, then use **Run Project**
   or copy `build/picorv_lab.uf2` onto the `RP2350` drive that appears.

### Linux (command line)

```sh
git clone --recurse-submodules https://github.com/raspberrypi/pico-sdk.git ~/pico-sdk
export PICO_SDK_PATH=~/pico-sdk          # or point it at an existing checkout

cd picorv-lab
mkdir build && cd build
cmake -G Ninja -DPICO_BOARD=pico2_w ..   # add -DWIFI_SSID=... -DWIFI_PASSWORD=... if you like
ninja
# hold BOOTSEL, plug in, then:
cp picorv_lab.uf2 /media/$USER/RP2350/
```

(`make` works too: leave out `-G Ninja` and run `make -j`.)

The web page (`web/index.html`) is gzipped into the firmware by a pure-CMake
build step, so editing the page needs no Python or shell tools on Windows
either. Just rebuild.

## 3. Use it

1. Open a serial monitor on the Pico's USB port (VS Code: **Serial Monitor**
   tab, any baud rate). It prints where to go, for example:
   ```
   [rv] core 1 is running RISC-V (archsel_status=0x2, launch #1)
   [wifi] connected: open http://192.168.1.57  or  http://picorv.local
   ```
2. Open that address in a browser on the same network. `http://picorv.local`
   works on iPhone, Mac, and usually Windows 10/11. Otherwise use the IP.
3. **Hotspot mode:** join the Wi-Fi network **PicoRV-Lab** (password `riscvlab`),
   then open **http://192.168.4.1**. Your phone may warn about "no internet",
   which is expected.
4. Pick an example from **Examples...**, press **Assemble & Simulate**, then
   **Run** or **Step**.

The **Help** tab inside the app has the memory map, all ecalls, every
instruction, pseudo-instructions, directives, error explanations, and shortcuts.

Keyboard shortcuts:

| Key | Action |
|-----|--------|
| Ctrl+Enter | Assemble & simulate |
| F5 | Run |
| F10 | Step |
| Shift+F10 | Prev (back-step) |
| Esc | Stop |
| Ctrl+/ | Comment or uncomment lines |

Only one browser tab controls the Pico at a time. Opening the page somewhere
else takes over, and the old tab offers a "Use it here" button.

## How it works (short version)

| Piece | Where |
|---|---|
| Arm core 0: Wi-Fi (STA, or AP + DHCP), HTTP + WebSocket server, mDNS | `src/main.c`, `src/wifi.c`, `src/dhcpd.c`, `src/net_http.c`, `src/app.c` |
| Switching core 1 to RISC-V, running/stepping/breakpoints/ecalls, watchdog | `src/rv_core1.c` |
| Instruction analysis for single-step and back-step | `src/rv_decode.c` |
| The RISC-V M-mode supervisor on core 1 (traps, PMP, timer, counters) | `riscv/supervisor.S` |
| The web app: editor, assembler, simulator, help | `web/index.html` (one self-contained file) |

The steps, in order:

1. Core 0 holds core 1 in reset, sets the OTP `ARCHSEL` register so core 1
   comes up as RISC-V, and releases it.
2. Core 0 does the bootrom's multicore launch handshake over the SIO FIFO.
   Core 1 then runs the supervisor, which sets up the PMP and waits for
   commands.
3. **Run.** Core 1 enters your code in user mode with a 1 ms timer tick. Ticks
   are handled on core 1 unless core 0 asked it to stop, so Stop and the time
   limit always work, even on `j .`.
4. **Step.** Hazard3 has no software single-step. Instead, core 0 decodes the
   instruction at `pc`, plants a `c.ebreak` at every place it can go next, and
   lets it run. Before stepping, core 0 saves the bytes the instruction is
   about to overwrite. That is what **Prev** uses to undo the step.
5. **Errata handled.** RP2350-E6: PMP R/W/X bits are transposed. RP2350-E7:
   user mode honours `mstatus.MIE`, so `MPIE` is set before every `mret`.

## Developing and testing

GitHub Actions runs all the tests below on every push, and builds the firmware (the `.uf2` is under the
run's Artifacts).

- **Work on the web page without flashing:** `node tools/mock_pico.mjs`, then open
  http://localhost:8080. This is a stand-in Pico that speaks the same protocol, with the
  simulator that's in the page. It needs Node 18+ and no packages.
- **The simulator against QEMU:** `node test/sim_vs_qemu.mjs`. Every instruction with extreme and random
  operands has to give the same result. Needs `binutils-riscv64-linux-gnu` and `qemu-user-static`.
- **Assembler against GNU as:** `node test/asm_vs_gnu.mjs`. Every instruction and pseudo-instruction with
  random operands, labels, data and expressions has to give the same machine code, bit for bit. Needs
  `binutils-riscv64-linux-gnu`.
- **Every example in a browser,** against the mock Pico and without one: `python3 test/web_test.py` (needs `playwright`).
- **Decoder unit test:**
  `cc -I src -o test_decode test/test_decode.c src/rv_decode.c && ./test_decode`
- **Core 0 + core 1 end-to-end test.** This runs the real `rv_core1.c` against
  an emulated Hazard3 executing the real supervisor binary. It needs Linux or
  WSL, because the link options keep addresses below 4 GB:
  ```sh
  cc -O1 -DPICORV_HOST_TEST -I test -I src -no-pie -Wl,-Ttext-segment=0x10000000 \
     test/host_core1_test.c src/rv_core1.c src/rv_decode.c -lpthread -o core1test && ./core1test
  ```
- **Changing `riscv/supervisor.S`:** run `riscv/build_supervisor.sh` (Linux/macOS) or
  `riscv/build_supervisor.ps1` (Windows) to regenerate `src/rv_supervisor_blob.h`.
  This needs LLVM (clang, ld.lld) and Python 3.

## Troubleshooting

- **Red banner "The RISC-V core isn't running".** Core 1 didn't come up as
  RISC-V. The banner and the USB serial log say which step failed. Try
  **Restart core 1** in Settings. If it keeps failing, the serial log shows
  exactly which step of the launch failed.
- **No page at picorv.local.** Use the IP from the serial log. On the hotspot,
  it's always `192.168.4.1`.
- **Wrong Wi-Fi password, or network not found.** The Pico falls back to the
  hotspot after about 20 s, and the serial log says why.
- **The build complains about RISC-V.** The project must be built for the Arm
  platform (`rp2350-arm-s`). Re-import or reconfigure with the Arm toolchain.
- **"Paused (time limit)".** Your program ran longer than the limit (default 10 s).
  Change it in Settings, where 0 means no limit.

## Limits

- 16 KB of code, 32 KB of initialized data, and a 64 KB sandbox in total
  (data + heap + stack share 48 KB).
- No compressed instructions from the assembler; it always emits 32-bit
  encodings. No floating point, because Hazard3 has no FPU.
- **Prev** can undo single steps only. A full-speed Run executes natively and
  can't be undone.
- Addresses are real physical addresses (around `0x2001xxxx`), not Venus's
  `0x00000000` / `0x10000000`. Use labels and your code works in both.

## License

MIT, see [LICENSE](LICENSE). `pico_sdk_import.cmake` is copied from the Raspberry Pi Pico SDK and keeps its BSD-3-Clause license (see the header in that file).
