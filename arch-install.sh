#!/bin/bash

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "This script requires root privileges. Re-running with sudo..."
    exec sudo "$0" "$@"
fi

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "${script_dir}"

module_name="hp-wmi-fan-and-backlight-control"
# Populated from the cloned module's dkms.conf so a version bump upstream
# never leaves this installer pinned to a stale number.
module_version=""

read_module_version_from_dkms_conf() {
    local conf="$1"
    [[ -r "${conf}" ]] || return 1
    local version
    version="$(sed -n 's/^[[:space:]]*PACKAGE_VERSION=["'\'']*\([^"'\'' ]*\).*/\1/p' "${conf}" | head -n 1)"
    [[ -n "${version}" ]] || return 1
    printf '%s' "${version}"
}

verify_hp_wmi_fan_interface() {
    local hwmon_path

    hwmon_path="$(find /sys/devices/platform/hp-wmi/hwmon -mindepth 1 -maxdepth 1 -type d -name 'hwmon*' 2>/dev/null | sort -V | tail -n 1 || true)"
    if [[ -z "${hwmon_path}" ]]; then
        echo "Error: hp_wmi hwmon directory not found." >&2
        return 1
    fi

    if [[ ! -e "${hwmon_path}/fan1_target" || ! -e "${hwmon_path}/fan2_target" ]]; then
        echo "Error: Patched hp_wmi fan target controls are missing under ${hwmon_path}." >&2
        return 1
    fi

    return 0
}

warn_if_keyboard_interface_missing() {
    if [[ ! -e /sys/class/leds/hp::kbd_backlight && ! -e /sys/devices/platform/hp-wmi/rgb_zones/zone00 ]]; then
        echo "Warning: Patched hp_wmi keyboard lighting interface was not detected. Fan control can still work on this model." >&2
    fi
}

resolve_hp_wmi_module_path() {
    modprobe --show-depends hp_wmi 2>/dev/null \
        | awk '$1 == "insmod" && $2 ~ /\/hp-wmi\.ko($|\.(gz|xz|zst)$)/ { print $2 }' \
        | tail -n 1
}

hp_wmi_module_path_is_dkms() {
    local module_path="${1:-}"

    case "${module_path}" in
        */extra/hp-wmi.ko|*/extra/hp-wmi.ko.*|*/updates/hp-wmi.ko|*/updates/hp-wmi.ko.*|*/updates/dkms/hp-wmi.ko|*/updates/dkms/hp-wmi.ko.*)
            return 0
            ;;
    esac

    return 1
}

reload_patched_hp_wmi() {
    local attempts=0
    local module_path=""

    echo "--> Reloading patched hp-wmi module..."
    modprobe led_class_multicolor >/dev/null 2>&1 || true

    module_path="$(resolve_hp_wmi_module_path || true)"
    if ! hp_wmi_module_path_is_dkms "${module_path}"; then
        if [[ -n "${module_path}" ]]; then
            echo "Error: modprobe hp_wmi resolved to an unexpected module path: ${module_path}" >&2
        else
            echo "Error: Unable to determine which hp_wmi module modprobe would load." >&2
        fi
        return 1
    fi

    if [[ -d /sys/module/hp_wmi ]]; then
        modprobe -r hp_wmi || rmmod hp_wmi
    fi

    modprobe hp_wmi

    until verify_hp_wmi_fan_interface; do
        attempts=$((attempts + 1))
        if (( attempts >= 3 )); then
            return 1
        fi
        sleep 1
    done

    warn_if_keyboard_interface_missing

    return 0
}

install_arch_dependencies() {
    local packages=(meson ninja gtk4 git dkms sudo python libnotify)
    declare -A header_packages=()
    local module_dir=""
    local pkgbase_path=""
    local kernel_release=""
    local kernel_pkg=""
    local header_pkg=""

    for module_dir in /usr/lib/modules/*; do
        [[ -d "${module_dir}" ]] || continue
        [[ -r "${module_dir}/pkgbase" || -d "${module_dir}/build" ]] || continue

        pkgbase_path="${module_dir}/pkgbase"
        kernel_release="$(basename "${module_dir}")"

        if [[ -r "${pkgbase_path}" ]]; then
            kernel_pkg="$(<"${pkgbase_path}")"
            kernel_pkg="${kernel_pkg//[[:space:]]/}"
            header_pkg="${kernel_pkg}-headers"

            if pacman -Si "${header_pkg}" >/dev/null 2>&1; then
                header_packages["${header_pkg}"]=1
                echo "Detected kernel '${kernel_pkg}' (${kernel_release}); queued '${header_pkg}'."
                continue
            fi

            echo "Warning: Unable to find package '${header_pkg}' for kernel '${kernel_pkg}' (${kernel_release})."
        else
            echo "Warning: Unable to read kernel package info at '${pkgbase_path}'."
        fi

        header_packages[linux-headers]=1
    done

    if [[ ${#header_packages[@]} -eq 0 ]]; then
        echo "Warning: No kernel headers detected; defaulting to 'linux-headers'."
        header_packages[linux-headers]=1
    fi

    for header_pkg in "${!header_packages[@]}"; do
        packages+=("${header_pkg}")
    done

    pacman -S --needed --noconfirm "${packages[@]}"
}

ensure_users_and_groups() {
    echo "--> Creating secure users and groups..."

    if ! getent group victus >/dev/null; then
        groupadd --system victus
        echo "Group 'victus' created."
    else
        echo "Group 'victus' already exists."
    fi

    if ! getent group victus-backend >/dev/null; then
        groupadd --system victus-backend
        echo "Group 'victus-backend' created."
    else
        echo "Group 'victus-backend' already exists."
    fi

    if ! id -u victus-backend >/dev/null 2>&1; then
        useradd --system -g victus-backend -s /usr/bin/nologin victus-backend
        echo "User 'victus-backend' created."
    else
        echo "User 'victus-backend' already exists."
    fi

    if [[ " $(id -nG victus-backend) " != *" victus "* ]]; then
        usermod -aG victus victus-backend
        echo "User 'victus-backend' added to the 'victus' group."
    fi

    if [[ -n "${SUDO_USER:-}" && " $(id -nG "${SUDO_USER}") " != *" victus "* ]]; then
        usermod -aG victus "${SUDO_USER}"
        echo "User '${SUDO_USER}' added to the 'victus' group."
    fi
}

install_helpers_and_sudoers() {
    echo "--> Installing helper scripts and sudoers..."
    install -m 0755 backend/src/set-fan-speed.sh /usr/bin/set-fan-speed.sh
    install -m 0755 backend/src/set-fan-mode.sh /usr/bin/set-fan-mode.sh
    install -m 0755 backend/src/set-rgb-zone.sh /usr/bin/set-rgb-zone.sh
    install -m 0755 backend/src/set-rgb-zones.sh /usr/bin/set-rgb-zones.sh
    rm -f /etc/sudoers.d/victus-fan-sudoers
    install -m 0440 victus-control-sudoers /etc/sudoers.d/victus-control-sudoers
    if command -v visudo >/dev/null 2>&1; then
        visudo -cf /etc/sudoers.d/victus-control-sudoers >/dev/null
    fi
}

install_temperature_monitor() {
    echo "--> Installing temperature monitor (per-user notifications)..."
    install -m 0755 monitor/victus-monitor.py /usr/bin/victus-monitor
    install -D -m 0644 monitor/victus-monitor.service \
        /usr/lib/systemd/user/victus-monitor.service
    systemctl daemon-reload

    # The monitor runs in the desktop user's session (needs their D-Bus for
    # notifications), so enable it for the invoking user, not root.
    if [[ -n "${SUDO_USER:-}" ]]; then
        local uid
        uid="$(id -u "${SUDO_USER}")"
        if sudo -u "${SUDO_USER}" \
               XDG_RUNTIME_DIR="/run/user/${uid}" \
               systemctl --user enable --now victus-monitor.service 2>/dev/null; then
            echo "Enabled victus-monitor.service for user '${SUDO_USER}'."
        else
            echo "Note: could not enable victus-monitor for '${SUDO_USER}' now" \
                 "(no active session?). It will start on next login."
        fi
    else
        echo "Note: run the installer with sudo from your desktop user to" \
             "auto-enable the temperature monitor. Otherwise enable it with:" \
             "systemctl --user enable --now victus-monitor.service"
    fi
}

install_hp_wmi_dkms() {
    local wmi_root="wmi-project"
    local wmi_repo="${wmi_root}/hp-wmi-fan-and-backlight-control"
    local module_dir=""
    local kernel_release=""
    local kernel_status=""
    declare -a kernels_needing_install=()

    echo "--> Installing patched hp-wmi kernel module..."
    mkdir -p "${wmi_root}"

    if [[ -d "${wmi_repo}/.git" ]]; then
        git -C "${wmi_repo}" fetch origin master
        git -C "${wmi_repo}" reset --hard origin/master
    else
        git clone https://github.com/Batuhan4/hp-wmi-fan-and-backlight-control.git "${wmi_repo}"
    fi

    pushd "${wmi_repo}" >/dev/null

    module_version="$(read_module_version_from_dkms_conf dkms.conf)" || {
        echo "Error: could not read PACKAGE_VERSION from dkms.conf." >&2
        exit 1
    }
    echo "Detected hp-wmi module version ${module_version}."

    if dkms status -m "${module_name}" -v "${module_version}" >/dev/null 2>&1; then
        dkms remove "${module_name}/${module_version}" --all || true
    fi

    dkms add .

    for module_dir in /usr/lib/modules/*; do
        [[ -d "${module_dir}" ]] || continue
        [[ -d "${module_dir}/build" || -d "${module_dir}/source" ]] || continue
        kernel_release="$(basename "${module_dir}")"
        kernel_status="$(dkms status -m "${module_name}" -v "${module_version}" -k "${kernel_release}" || true)"
        if [[ "${kernel_status}" != *"installed"* ]]; then
            kernels_needing_install+=("${kernel_release}")
        fi
    done

    if [[ ${#kernels_needing_install[@]} -eq 0 ]]; then
        echo "hp-wmi module is already installed via DKMS for all detected kernels."
    else
        echo "Installing hp-wmi module for kernels: ${kernels_needing_install[*]}"
        for kernel_release in "${kernels_needing_install[@]}"; do
            dkms install "${module_name}/${module_version}" -k "${kernel_release}"
        done
    fi

    popd >/dev/null

    reload_patched_hp_wmi
}

build_and_install_app() {
    echo "--> Building and installing the application..."
    meson setup build --wipe --prefix=/usr
    meson compile -C build
    meson install -C build

    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database /usr/share/applications || true
    fi

    if command -v gtk-update-icon-cache >/dev/null 2>&1; then
        gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
    fi
}

enable_omen_hotkey() {
    echo "--> Enabling the OMEN key listener..."

    # The binary, the user unit and the udev rule are installed by meson, so
    # this only has to switch the service on for the desktop user. It opens the
    # hotkey input device, which the udev rule hands to the victus group.
    if [[ -n "${SUDO_USER:-}" ]]; then
        local uid
        uid="$(id -u "${SUDO_USER}")"
        if sudo -u "${SUDO_USER}" \
               XDG_RUNTIME_DIR="/run/user/${uid}" \
               systemctl --user enable --now victus-hotkeyd.service 2>/dev/null; then
            echo "Enabled victus-hotkeyd.service for user '${SUDO_USER}'."
        else
            echo "Note: could not enable victus-hotkeyd for '${SUDO_USER}' now" \
                 "(no active session?). It will start on next login."
        fi
    else
        echo "Note: run the installer with sudo from your desktop user to" \
             "auto-enable the OMEN key. Otherwise enable it with:" \
             "systemctl --user enable --now victus-hotkeyd.service"
    fi
}

start_services() {
    echo "--> Configuring and starting backend service..."

    systemd-tmpfiles --create || echo "Warning: Failed to create tmpfiles, continuing..."
    systemctl daemon-reload
    udevadm control --reload-rules
    # input is included for the OMEN key rule, which sits on the hotkey device.
    udevadm trigger --subsystem-match=hwmon --subsystem-match=leds --subsystem-match=input || true
    # The four-zone RGB rule sits on the platform device, not on hwmon/leds.
    udevadm trigger --subsystem-match=platform --sysname-match=hp-wmi || true
    udevadm settle || true

    systemctl enable --now victus-healthcheck.service || true
    systemctl enable victus-backend.service
    systemctl restart victus-backend.service
    sleep 2
    systemctl is-active --quiet victus-backend.service
}

echo "--- Starting Victus Control Installation (Arch) ---"
echo "--> Installing required packages..."
install_arch_dependencies
ensure_users_and_groups
install_helpers_and_sudoers
install_temperature_monitor
install_hp_wmi_dkms
build_and_install_app
enable_omen_hotkey
start_services

echo
echo "--- Installation Complete! ---"
echo
echo "IMPORTANT: For the group changes to take full effect, please log out and log back in."
echo "After logging back in, you can launch the application from your desktop menu or by running 'victus-control'."
