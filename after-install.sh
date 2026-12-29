#!/bin/bash
################################################################################
# OpenHD
# 
# Licensed under the GNU General Public License (GPL) Version 3.
# 
# This software is provided "as-is," without warranty of any kind, express or 
# implied, including but not limited to the warranties of merchantability, 
# fitness for a particular purpose, and non-infringement. For details, see the 
# full license in the LICENSE file provided with this source code.
# 
# Non-Military Use Only:
# This software and its associated components are explicitly intended for 
# civilian and non-military purposes. Use in any military or defense 
# applications is strictly prohibited unless explicitly and individually 
# licensed otherwise by the OpenHD Team.
# 
# Contributors:
# A full list of contributors can be found at the OpenHD GitHub repository:
# https://github.com/OpenHD
# 
# © OpenHD, All Rights Reserved.
################################################################################

# Seek and FLIR cameras need the loopback driver at boot. Ignore commented
# entries and accept an existing module line with options.
ensure_loopback_module() {
    local modules_file="$1"
    if [[ -f "$modules_file" ]] && grep -Eq '^[[:space:]]*v4l2loopback([[:space:]]|$)' "$modules_file"; then
        return 0
    fi
    if [[ -s "$modules_file" && -n "$(tail -c 1 "$modules_file")" ]]; then
        printf '\n' >> "$modules_file"
    fi
    printf '%s\n' v4l2loopback >> "$modules_file"
}

systemctl daemon-reload
if [[ -f /etc/systemd/system/openhd-fleet-setup.service ]]; then
    systemctl enable --now openhd-fleet-setup.service
fi
systemctl enable openhd.service
if [[ -f /etc/systemd/system/openhd-npu-detection.socket ]]; then
    systemctl enable --now openhd-npu-detection.socket || true
fi

# SysUtils owns Artosyn hardware detection and starts this service only after an
# Artosyn device is present.  Do not make the optional daemon part of every
# system's boot, and remove enablement left behind by older packages.
if systemctl list-unit-files openhd-artosyn.service >/dev/null 2>&1; then
    systemctl disable openhd-artosyn.service || true
fi

if command -v ldconfig >/dev/null 2>&1; then
    ldconfig || true
fi

# Free the Jetson UART for telemetry, even if the console is already disabled.
for action in stop disable; do
    systemctl "$action" nvgetty.service || true
done
ensure_loopback_module /etc/modules

if [ "$(uname -m)" == "x86_64" ]; then
    if ! uname -a | grep -q "azure"; then

        whiptail --title "OpenHD" --yesno "You are about to install OpenHD to your Computer. Do you want to install the required drivers ?" 10 50

        if [ $? -eq 0 ]; then
            echo "Installing drivers..."
            whiptail --title "OpenHD" --yesno "You are about to install OpenHD Drivers. Continue ?" 10 50
            if [ $? -eq 0 ]; then
            whiptail --title "Installing drivers" --msgbox "Installing drivers..." 10 50
            git clone https://github.com/OpenHD/rtl88x2bu /usr/src/rtl88x2bu-5.13.1
            git clone https://github.com/OpenHD/rtl8812au /usr/src/rtl8812au-git
            echo "Installing RTL8812AU..."
            cd /usr/src/rtl8812au-git
            ./dkms-install.sh || { echo "Failed to install RTL8812AU"; exit 1; }
            echo "RTL8812AU installed successfully."
            echo "Installing RTL8812BU..."
            cd /usr/src/rtl88x2bu-5.13.1
            sed -i 's/PACKAGE_VERSION="@PKGVER@"/PACKAGE_VERSION="5.13.1"/g' /usr/src/rtl88x2bu-5.13.1/dkms.conf
            dkms add -m rtl88x2bu -v 5.13.1 || { echo "Failed to install RTL8812BU"; exit 1; }
            dkms autoinstall
            echo "RTL8812BU installed successfully."  
            else
                whiptail --title "OpenHD Installation" --msgbox "Installation aborted. Stopped Installation." 10 50
                exit 0
            fi
        else
            whiptail --title "OpenHD Installation" --msgbox "No Drivers installed, please make sure to manually do that before running OpenHD!" 10 50
        fi
        echo "copying shortcuts"
        sudo chmod a+x /usr/share/applications/OpenHD*.desktop
        sudo chmod a+x /usr/share/applications/QOpenHD*.desktop
        for homedir in /home/*; do sudo cp /usr/share/applications/OpenHD*.desktop "$homedir"/Desktop/; done
        for homedir in /home/*; do sudo cp /usr/share/applications/QOpenHD*.desktop "$homedir"/Desktop/; done
        chmod +777 /etc/profile.d/desktop-truster.sh
        chmod a+x /etc/profile.d/desktop-truster.sh
    fi
fi
