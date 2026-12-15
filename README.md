<div align="center">

<img src="frontend/victus-icon.svg" width="96" alt="victus-control logo">

# victus-control

**Fan control and keyboard lighting for HP Victus / Omen laptops on Linux.**

Stock firmware parks both fans near **2000 RPM** in AUTO while the CPU cooks.
`victus-control` gives you a real fan curve, animated RGB backlighting, a
privileged backend, a GTK4 desktop app, and a GNOME Shell extension.

<br>

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-00d9ff?style=for-the-badge&logo=gnu&logoColor=white)](LICENSE)
[![Platform](https://img.shields.io/badge/Linux-systemd-00d9ff?style=for-the-badge&logo=linux&logoColor=white)](#system-requirements)
[![GTK4](https://img.shields.io/badge/GTK-4-00d9ff?style=for-the-badge&logo=gtk&logoColor=white)](https://www.gtk.org/)
[![PRs Welcome](https://img.shields.io/badge/PRs-welcome-00e676?style=for-the-badge)](#contributing)

[![Arch](https://img.shields.io/badge/Arch-supported-1793d1?style=flat-square&logo=archlinux&logoColor=white)](#install--update)
[![Fedora](https://img.shields.io/badge/Fedora-supported-51a2da?style=flat-square&logo=fedora&logoColor=white)](#fedora-notes)
[![Ubuntu](https://img.shields.io/badge/Ubuntu-supported-e95420?style=flat-square&logo=ubuntu&logoColor=white)](#ubuntu--debian-notes)
[![GNOME](https://img.shields.io/badge/GNOME-45%E2%80%9349-4a86cf?style=flat-square&logo=gnome&logoColor=white)](#gnome-shell-extension)

</div>

---

<div align="center">

<img src="docs/images/screenshot-dashboard.png" width="620" alt="victus-control dashboard">

*One page: how the laptop is doing and what the fans are up to, then the keyboard light.*

</div>

---

## Contents

- [Why victus-control](#why-victus-control)
- [Quick install](#quick-install)
- [Support matrix](#support-matrix)
- [Secure Boot / userspace alternative](#secure-boot--userspace-alternative)
- [System requirements](#system-requirements)
- [Install & update](#install--update)
- [The OMEN key](#the-omen-key)
- [Daily usage](#daily-usage)
- [Telemetry history](#telemetry-history)
- [Lighting effects](#lighting-effects)
- [Cinnamon applet](#cinnamon-applet)
- [GNOME Shell extension](#gnome-shell-extension)
- [Developing](#developing)
- [Troubleshooting](#troubleshooting)
- [Contributing](#contributing)
- [License](#license)

---

## Why victus-control

| | Feature | What it does |
| :-: | --- | --- |
| 🌀 | **Better Auto** | Samples CPU/GPU temperature and utilisation every ~2 s, clamps to each fan's hardware maximum, and reapplies targets every 90 s with the firmware-required 10 s stagger. Fans climb smoothly with load instead of idling at 2000 RPM like HP's AUTO. |
| 🎚️ | **Manual mode** | Eight RPM steps (~2000 ➜ 5800/6100 RPM) with per-fan precision and watchdog refreshes that keep settings alive through firmware quirks. |
| 🌈 | **Animated lighting** | Single-zone and four-zone RGB, brightness, and rainbow / breathe / flow animations that keep running after the app is closed. |
| 📊 | **Analog telemetry** | Fan dials whose blades turn with the real RPM, and thermometers that shift colour as they heat. |
| 📈 | **History graphs** | Recent temperature, fan speed, CPU/GPU load, RAM and VRAM, one chart per unit on the same time axis. |
| 🖥️ | **Panel integration** | Fan and keyboard controls from the panel — a Cinnamon applet and a GNOME Shell extension. |

> [!WARNING]
> Validated primarily on **HP Victus 16-s00xxxx** and contributor-tested on the Fedora/Arch variants listed in PRs and issues. Other models may work but are not guaranteed — **monitor your thermals**. On **HP Victus 15 fa0xxx**, manual fan speeds appear unsupported; only `MAX`, `AUTO`, and Better Auto are known to behave.

---

## Quick install

```bash
curl -fsSL https://raw.githubusercontent.com/Batuhan4/victus-control/main/bootstrap.sh | bash
```

The bootstrap script downloads the current `main` branch into a temporary directory and runs `install.sh`.

> [!CAUTION]
> Do **not** pipe this into `sudo`. `install.sh` elevates itself and needs to know the original desktop user to set up the GNOME extension.

---

## Support matrix

| Component | Status |
| --- | --- |
| **Main installer** | Arch-based, Fedora, and Ubuntu/Debian-based distros |
| **Desktop app** | GTK4, installed by the main project installer |
| **GNOME Shell extension** | GNOME Shell 45–49 listed in the extension manifest; auto-installed by `install.sh` when GNOME is present |
| **Ubuntu / Debian** | Contributor-tested on Ubuntu 24.04 LTS (GNOME 46); other Debian-based distros use the same path but are less tested |

---

## Secure Boot / userspace alternative

If you can't load the patched `hp-wmi` DKMS module — most notably on **Ubuntu with Secure Boot enabled**, where unsigned out-of-tree modules are rejected — see [`victus-fan/`](victus-fan/).

It is a self-contained **userspace** controller that drives the **stock** in-tree `hp-wmi` driver (two-state `pwm1_enable`, no kernel module), tying fan speed to your power profile and CPU / iGPU / NVIDIA temperature via a small daemon + CLI (no GUI). Tested on an HP Victus 15-fb0xxx running Ubuntu 26.04 — see [`victus-fan/README.md`](victus-fan/README.md).

> [!IMPORTANT]
> **Pick one fan controller, not both.** `victus-fan` and the main `victus-backend` both write the same `pwm1_enable` knob; running both at once makes them fight over the fans. Use `victus-fan` **instead of** the DKMS stack on machines where the patched module can't load — not alongside it.

---

## System requirements

| Requirement | Detail |
| --- | --- |
| OS | 64-bit Linux with `systemd` |
| Package manager | `pacman` (Arch), `dnf` (Fedora), or `apt-get` (Ubuntu/Debian) |
| Desktop | GNOME Shell 45–49 for the panel extension (optional) |
| Privileges | Root, for the DKMS module, sudoers rules, and systemd units |

---

## Install & update

### Bootstrap one-liner

```bash
curl -fsSL https://raw.githubusercontent.com/Batuhan4/victus-control/main/bootstrap.sh | bash
```

Use this if you want a temporary checkout and the shortest install path.

### Git clone installer

```bash
git clone https://github.com/Batuhan4/victus-control.git
cd victus-control
sudo ./install.sh
```

The wrapper routes to `arch-install.sh`, `fedora-install.sh`, or `ubuntu-install.sh` based on your OS. On GNOME systems it also installs the panel extension for the desktop user automatically.

The installer handles dependency install, user/group creation, DKMS module registration, build + install, and restarts `victus-backend.service`.

> [!NOTE]
> Log out and back in afterwards so your user joins the `victus` group.

### Fedora notes

- Validated by contributors on `HP Victus 16-S0046NT` with Fedora 43.
- The Fedora installer verifies that the patched `hp_wmi` module is actually active before starting the backend.
- If you recently updated the kernel, reboot first so the running kernel matches the installed `kernel-devel` package.

### Ubuntu / Debian notes

- Contributor-tested on Ubuntu 24.04 LTS (GNOME 46) with an HP Victus 16.
- The installer accepts DKMS-managed `hp_wmi` module layouts used by both `/extra` and `/updates/dkms`.
- Secure Boot can block the DKMS module from loading. If install succeeds but `hp_wmi` still does not load, enroll the MOK key with `sudo mokutil --import /var/lib/shim-signed/mok/MOK.der` or disable Secure Boot, then reboot.

### Background services

| Unit | Role |
| --- | --- |
| `victus-healthcheck.service` | Runs at boot to ensure the patched `hp-wmi` DKMS module is built for the current kernel and `hp_wmi` is loaded before the backend starts |
| `victus-backend.service` | Starts at boot and stays active, keeping Better Auto and the lighting applied even with no UI client connected |
| `victus-hotkeyd.service` | A **user** unit that watches for the dedicated OMEN key and opens the dashboard. See [The OMEN key](#the-omen-key) |

---

## The OMEN key

The dedicated OMEN key above the keyboard opens Victus Control.

The `hp-wmi` driver reports that key on its `HP WMI hotkeys` input device as
`KEY_PROG2` (scancodes `0x21a5` and `0x21a8` both map to it). `victus-hotkeyd`
watches for it and runs `victus-control`. The app is a single instance, so
pressing the key again raises the window that is already open rather than
stacking up a second dashboard.

It runs as a *user* service, not a system one, because it has to launch a GUI
into the session that owns the display:

```bash
systemctl --user status victus-hotkeyd.service
systemctl --user disable --now victus-hotkeyd.service   # to turn it off
```

Reading the hotkey device needs permission, which
`/etc/udev/rules.d/99-victus-hotkey.rules` grants to the `victus` group. That
device only carries the firmware hotkeys — brightness, mic mute, OMEN — never
the typing keyboard, so this does not expose keystrokes. It is deliberately
narrower than adding your user to the `input` group, which would hand over every
input device including the real keyboard.

If the key does nothing, check in this order:

```bash
systemctl --user is-active victus-hotkeyd     # should print "active"
ls -l /dev/input/by-path/*event-kbd           # device present at all?
journalctl --user -u victus-hotkeyd -n 20     # should say it is watching
```

The event node number is not stable across reboots or DKMS rebuilds, so the
daemon finds the device by name and re-scans every 5 s if it disappears — a
module reload does not require restarting the service.

---

## Daily usage

Launch the GTK app (`victus-control`) or use the CLI client (`test_backend.py`).
Press the OMEN key, or pick it from the desktop menu.

Everything lives on one page, with a card per subsystem.

**Cooling card** — opens with the answer in words, such as *Cool: 54°C* and who runs the fans at what speed. When the laptop is hot and a safer mode is available, a button beside it switches to that mode.

A segmented control offers `Auto`, `Better Auto`, `Manual` and `Max`, one click each, with a line under it saying what the active profile does:

- *Better Auto* keeps fans in manual PWM and adjusts RPM from temperature and utilisation — ideal for gaming or heavy workloads. It is the default on boards that support it, until you pick something else.
- *Manual* starts at the step nearest the current fan speed. The slider shows the RPM of fan 1 and what fan 2 gets; fan 2 honours the 10 s offset automatically. The backend carries out both halves itself, so closing the window in between is safe; choosing another mode or speed, in any program, cancels what is left.
- *Max* runs both fans flat out, and is tinted amber while active so it never passes for the resting state.

**The profile you pick is remembered.** The backend saves it (and the manual speed, in `Manual`) to `/var/lib/victus-control/fan.conf` and applies it again when the service starts, so `Max` is still `Max` after a reboot. It does not matter whether the choice was made in the app, the panel applet or the GNOME extension. A Manual profile is saved once both fan speeds have been applied successfully. If either target cannot be restored at startup, or set when Manual is switched on from the app or the applet, the firmware curve takes over.

Fan speed and temperature are shown as dials with the value and a word under each. The ring around a fan fills with its speed, and a stopped fan renders grey and says so. Temperatures count as warm from 70 °C and hot from 85 °C; both limits are marked on the thermometers.

> [!NOTE]
> On boards whose firmware exposes no fan speed targets, manual speed is removed from the card entirely and both `MANUAL` and `Better Auto` are dropped from the profile list, since both steer the fans through those targets. `AUTO` and `MAX` remain, and unless you saved `MAX` the backend leaves such boards on the firmware curve at start-up.

**Keyboard card** — a switch turns the backlight on and off and a segmented control picks the lighting style. *Solid* offers named colours and a picker for any other; on four-zone keyboards choose the keys first, or click them in the preview. The animated styles show a speed slider instead. There is no Apply step; changing anything applies it.

If the backend is not running, does not answer, or your user has no access to it yet, the window says so and gives the command that fixes it. It reconnects by itself.

Backend status: `systemctl status victus-backend.service` (logs via `journalctl -u victus-backend`).

---

## Telemetry history

Switch **History** on in the Cooling card to plot recent telemetry. Off by
default; the choice is remembered.

<div align="center">
<img src="docs/images/telemetry-history.png" width="700" alt="Telemetry history chart">
</div>

There is one chart per unit: temperature, fan speed, and load and memory in
percent, all on the same time axis. Click a legend entry to show or hide its
line (load and memory start hidden), and move the pointer over a chart to read
every line at that moment.

| Trace | Source |
| --- | --- |
| CPU / GPU temperature | the backend's sensors |
| Fan 1 / Fan 2 speed | the backend's sensors |
| CPU load, RAM | `/proc`, read directly |
| GPU load, VRAM | `GET_GPU_USAGE` / `GET_GPU_VRAM`, reusing the nvidia-smi call the fan loop already makes |

> [!NOTE]
> Ranges fit the data rather than starting at zero, because a fan at 5300 of
> 6000 RPM is a flat line on a zero-based axis. The axis is labelled, so a
> non-zero baseline is visible rather than implied.

## Lighting effects

| Effect | Behaviour |
| --- | --- |
| **Solid** | One fixed colour — the classic behaviour |
| **Rainbow** | The whole keyboard walks the hue wheel |
| **Breathe** | The current colour fades in and out |
| **Flow** | On four-zone Omen keyboards the hue travels left-to-right across the zones, so the colour flows along the board. Not offered on single-zone hardware, which has no geometry for it |

<div align="center">
<img src="docs/images/screenshot-solid.png" width="560" alt="Solid style on a four-zone keyboard">
<br>
<em><b>Solid</b> on a four-zone keyboard: pick the keys, then a colour. The card only shows the controls that apply.</em>
</div>

- The **Speed** slider sets how long one cycle takes, from 24 s down to about 1 s.
- Picking a static colour stops the animation. Whichever you chose last, an effect or a solid colour, is restored after a reboot.
- The animation runs in the backend, so lighting keeps going after the GUI is closed. It pauses while the backlight is switched off and resumes when it is switched back on.

> [!TIP]
> Controls that cannot do anything are not shown: **Flow** is absent on single-zone boards, the colours only appear for **Solid**, and the speed slider only for the animated styles.

---

## Cinnamon applet

For Cinnamon desktops (Linux Mint, and Cinnamon on Ubuntu/Fedora/Arch). Fan mode,
keyboard backlight and lighting effects from the panel, next to the battery and
volume icons — the same idea as the brightness slider in the battery menu, so the
desktop app is not needed for everyday adjustments.

<div align="center">

<img src="docs/images/cinnamon-applet-panel.png" width="620" alt="The applet in the Cinnamon panel">

*In the panel next to the battery and volume icons — showing CPU temperature at a glance.*

<br>

<img src="docs/images/cinnamon-applet.png" width="360" alt="Applet menu">

*The verdict and the readings first, then fan mode and lighting, then the last ten minutes.*

</div>

| | In the menu |
| :-: | --- |
| 📊 | **How it is doing** — a verdict in words, then CPU/GPU temperature and both fan speeds as tiles; warm from 70 °C, hot from 85 °C |
| 🌀 | **Fan mode** — Auto and Max (plus Better Auto and Manual where the firmware supports them) as a row of buttons, with a line saying what the active one does. Manual adds a speed slider in RPM. Remembered across reboots |
| ⌨️ | **Keyboard backlight** — on/off switch and, on single-zone boards, a brightness slider |
| 🌈 | **Lighting style** — Solid, Rainbow, Breathe (and Flow on four-zone boards) as a row of buttons, with a speed slider |

The panel itself shows CPU temperature by default; right-click → *Configure* to
show fan RPM instead, or just the icon. **History** at the bottom of the menu
shows or hides the charts.

```bash
bash cinnamon-applet/install.sh
```

`install.sh` runs this automatically when Cinnamon is detected. If the applet does
not appear, restart Cinnamon with <kbd>Alt</kbd>+<kbd>F2</kbd>, then `r`, Enter.

> [!NOTE]
> Controls that the hardware cannot honour are hidden rather than shown inert:
> **Manual** and **Better Auto** are absent where the firmware refuses fan speed targets, and
> **Flow** is absent on single-zone keyboards.

> [!TIP]
> The applet polls slowly (10 s) while its menu is closed and only speeds up to
> 2 s while you have it open, so it costs very little when you are not using it.
> The interval is configurable in its settings.

## GNOME Shell extension

Quick access to fan and keyboard controls from the top panel.

| | Feature |
| :-: | --- |
| 🌀 | **Fan mode control** — AUTO, Better Auto, MANUAL, MAX |
| 📊 | **Manual fan speed** — per-fan sliders with 8 RPM steps (visible in MANUAL mode) |
| ⌨️ | **Keyboard RGB** — 10 colour presets and a brightness slider |
| 🌡️ | **Live status** — real-time CPU temperature and fan RPM |

```bash
sudo ./install.sh
gnome-extensions enable victus-control@victus
```

`install.sh` installs the extension automatically on GNOME systems. You only need the manual `gnome-extensions enable ...` step after install or after logging back in.

<details>
<summary>Install the extension by itself</summary>

```bash
cd gnome-extension
bash ./install.sh
gnome-extensions enable victus-control@victus
```

</details>

**Requirements:** GNOME Shell 45–49 as declared in the [extension manifest](gnome-extension/metadata.json), and a running `victus-backend.service`. The extension can also be installed separately if the backend socket is available.

On GNOME Shell 50 or newer (including Fedora 44 and 45), the default version check prevents the panel extension from loading even if installation succeeds. This version check does not apply to the standalone GTK app.

See [gnome-extension/README.md](gnome-extension/README.md) for detailed documentation.

---

## Developing

```bash
meson setup build --prefix=/usr
meson compile -C build
sudo meson install -C build
```

- Tests: `meson test -C build`. They use a mock backend and temporary directories, never the fans or the keyboard. The app's tests need a display or `xvfb-run`, the applet's need `node`.
- Smoke test (requires the backend running): `python test_backend.py`
- The installer fetches `hp-wmi-fan-and-backlight-control`; it is git-ignored to keep the repo lean.

**Setting both fans.** The firmware wants 10 s between the fans. A client should leave that to the backend and send one command:

| Command | Reply |
| --- | --- |
| `SET_FAN_MODE MANUAL <rpm1> <rpm2>` | `OK` once Manual is on and fan 1 is set; fan 2 follows by itself |
| `SET_FAN_SPEEDS <rpm1> <rpm2>` | the same while Manual is already active |
| `GET_FAN_SPEEDS_RESULT` | how the latest of these went: `PENDING`, `OK`, `CANCELLED` (something newer took over) or `ERROR: …` |

A mode change or a newer accepted speed for the same fan cancels a fan 2 target that is still waiting. A failed replacement leaves the accepted target in place.

Existing clients can still use `SET_FAN_MODE <mode>` and `SET_FAN_SPEED <fan> <rpm>`. The updated app and applet require a backend with two-fan commands for Manual control. An older backend can still provide telemetry and switch to the other fan modes. Update it before applying Manual targets from the new controls.

`GET_KBD_EFFECT_COLOR` returns the undimmed colour (`R G B`) while Breathe is running.

---

## Troubleshooting

<details>
<summary><b>Fans ignore commands</b></summary>

Ensure the DKMS module is loaded:

```bash
dkms status | grep hp-wmi-fan-and-backlight-control
modprobe --show-depends hp_wmi | tail -n1
```

The last command should point at the DKMS-built `hp-wmi.ko` under `/updates/dkms/` on Arch or `/extra/` on other distros.

</details>

<details>
<summary><b>Fans stuck at one speed after the service starts</b></summary>

A few boards report software fan support but have a BIOS that ignores per-RPM targets. Better Auto then switches the fans to MANUAL and cannot steer them, leaving them pinned with the firmware curve disabled.

Check with the backend in Better Auto and the machine under load:

```bash
grep . /sys/devices/platform/hp-wmi/hwmon/hwmon*/fan*_input
journalctl -u victus-backend -n 20
```

If the RPM readings sit at one value while the `better-auto:` lines in the log keep raising the level, your board is affected. Keep the keyboard lighting and leave the fans to the firmware:

```bash
sudo mkdir -p /etc/systemd/system/victus-backend.service.d
printf '[Service]\nEnvironment=VICTUS_NO_FAN_CONTROL=1\n' | \
  sudo tee /etc/systemd/system/victus-backend.service.d/no-fan-control.conf
sudo systemctl daemon-reload && sudo systemctl restart victus-backend
```

With that set the backend puts the driver back into AUTO on every start, refuses fan commands from any client, and the app's cooling card shows fan speeds and temperatures only.

</details>

<details>
<summary><b>Permission errors</b></summary>

Confirm `victus` group membership, then re-run the installer:

```bash
groups $USER
sudo usermod -aG victus $USER
```

Log out and back in for the group change to take effect.

</details>

<details>
<summary><b>Socket missing</b></summary>

```bash
sudo systemd-tmpfiles --create
sudo systemctl restart victus-backend.service
```

</details>

<details>
<summary><b>GNOME extension missing after install</b></summary>

Log out and back in once, then:

```bash
gnome-extensions enable victus-control@victus
```

</details>

<details>
<summary><b>Uninstall</b></summary>

```bash
sudo systemctl disable --now victus-backend
sudo dkms remove hp-wmi-fan-and-backlight-control/$(dkms status -m hp-wmi-fan-and-backlight-control | sed -n 's#.*/\([^,]*\),.*#\1#p' | head -n1) --all
```

Substitute the version shown by `dkms status` if the command above does not resolve it.

</details>

---

## Contributing

See `AGENTS.md` for coding style, testing, and PR expectations. Hardware validation notes are very welcome in PR descriptions — this project lives on contributors reporting what does and does not work on their board.

## License

GPLv3. See [`LICENSE`](LICENSE) for the full text.
