# Copyright (C) 2024 Alif Semiconductor - All Rights Reserved.
# Use, distribution and modification of this code is permitted under the
# terms stated in the Alif Semiconductor Software License Agreement
#
# You should have received a copy of the Alif Semiconductor Software
# License Agreement with this file. If not, please write to:
# contact@alifsemi.com, or visit: https://alifsemi.com/license

SUMMARY = "Minimal boot requirements for the APSS"
DESCRIPTION = "The set of packages required to boot the APSS"
PR = "r18"

# Dependencies vary with DISTRO_FEATURES, so this must be set before
# inherit packagegroup. Otherwise the class snapshots PACKAGE_ARCH as
# "all" and inherits allarch, which rejects Debian-renamed deps such as
# libdrm -> libdrm2.
PACKAGE_ARCH = "${MACHINE_ARCH}"

inherit packagegroup

PACKAGES = " \
packagegroup-core-apss \
packagegroup-core-apss-base \
packagegroup-core-apss-iot \
packagegroup-core-apss-graphics \
packagegroup-core-apss-pdm"

SUMMARY_${PN} = "Application Processor SubSystem - Base and Core packages"
SUMMARY_${PN}-base = "Application Processor SubSystem - Base packages"
SUMMARY_${PN}-graphics = "Application Processor SubSystem - Base + Graphics packages"
SUMMARY_${PN}-iot = "Application Processor Subsystem - IoT Libraries + Applications"
SUMMARY_${PN}-pdm = "Application Processor Subsystem - PDM Libraries + Applications like ALSA"

RDEPENDS:${PN} = " \
${PN}-base \
${PN}-graphics \
${PN}-iot \
${PN}-pdm \
"
# Let core boot packagegroup does bot contain graphics packages
#${@bb.utils.contains('DISTRO_FEATURES', 'apss-graphics', 'packagegroup-apss-graphics', '', d)} \
#"

RDEPENDS:packagegroup-core-apss-base = " \
packagegroup-core-boot \
busybox-udhcpd \
busybox-udhcpc \
base-passwd \
filesystem-test \
flash-tool \
helloworld \
helloworld-daemon \
hyperram-test \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-debug', 'gdbserver', '', d)} \
${@bb.utils.contains_any('DISTRO_FEATURES', ['apss-sd-boot', 'apss-usb-boot'], '${SD_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-cdc200', '${CDC200_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-mipidsi', '${CDC200_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-d2d', '${GRAPHICS_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-mhu', '${MHU_WDOG_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-hwsem', '${HWSEM_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-crc', '${CRC_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-pdm', '${PDM_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-utimer', '${UTIMER_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-cpufreq', '${CPUFREQ_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-isp', '${ISP_PACKAGES}', '', d)} \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-spi', '${SPI_DMA_PACKAGES}', '', d)} \
"

SD_PACKAGES = " util-linux-fdisk \
                e2fsprogs-mke2fs \
                dosfstools \
"

GRAPHICS_PACKAGES = " \
	libdrm \
"

CDC200_PACKAGES = " \
	a32-linux-dd-testcases-cdc200 \
"

HWSEM_PACKAGES = " \
a32-linux-dd-testcases-hwsem \
"

MHU_WDOG_PACKAGES = " \
a32-linux-dd-testcases-mhu \
a32-linux-dd-testcases-watchdog \
"

AV_PACKAGES = " \
	alsa-utils \
	alsa-lib \
"

CRC_PACKAGES =  " \
a32-linux-dd-testcases-crc \
"

UTIMER_PACKAGES =  " \
a32-linux-dd-testcases-utimer \
"

PDM_PACKAGES = " \
alsa-utils-aplay \
"

CPUFREQ_PACKAGES =  " \
a32-linux-dd-testcases-cpufreq \
cpufrequtils \
"

# media-ctl is split out of v4l-utils. v4l2-ctl stays in v4l-utils.
# libcamera ships cam and the rkisp1 IPA.
ISP_PACKAGES = " \
libcamera \
capture \
v4l-utils \
media-ctl \
"

WIFI_PACKAGES = " \
    kmod \
    wpa-supplicant \
    iw \
    usbutils \
    wireless-regdb-static \
    linux-firmware-ralink \
    iputils-ping \
    kernel-module-cfg80211 \
    kernel-module-mac80211 \
    kernel-module-libarc4 \
    kernel-module-rt2x00lib \
    kernel-module-rt2x00usb \
    kernel-module-rt2800lib \
    kernel-module-rt2800usb \
"

SPI_DMA_PACKAGES = " \
a32-linux-dd-testcases-spi-dma \
"

RDEPENDS:packagegroup-core-apss-graphics = " \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-graphics', '${GRAPHICS_PACKAGES} ${AV_PACKAGES}', '', d)} \
"

RDEPENDS:packagegroup-core-apss-pdm = " \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-pdm', '${PDM_PACKAGES}', '', d)} \
"

RDEPENDS:packagegroup-core-apss-base += " \
    ${@bb.utils.contains('DISTRO_FEATURES', 'apss-wifi', '${WIFI_PACKAGES}', '', d)} \
"

IOT_PACKAGES = " \
                aws-iot-device-sdk-embedded-c \
                azure-iot-sdk-c \
"
RDEPENDS:packagegroup-core-apss-iot = " \
${@bb.utils.contains('DISTRO_FEATURES', 'apss-iot', '${IOT_PACKAGES}', '', d)} \
"
