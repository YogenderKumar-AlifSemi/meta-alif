# Copyright (C) 2026 Alif Semiconductor - All Rights Reserved.
# Use, distribution and modification of this code is permitted under the
# terms stated in the Alif Semiconductor Software License Agreement
#
# You should have received a copy of the Alif Semiconductor Software
# License Agreement with this file. If not, please write to:
# contact@alifsemi.com, or visit: https://alifsemi.com/license

SUMMARY = "Capture ISP (libcamera) and CPI raw frames at the same time"
DESCRIPTION = "Streams a processed, optionally scaled, image from the ISP \
through libcamera and a full size raw Bayer image from the CPI video node."

LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COREBASE}/meta/COPYING.MIT;md5=3da9cfbcb788c80a0384361b4de20420"
PR = "r1"

SRC_URI = "file://capture.cpp"
S = "${WORKDIR}"

DEPENDS = "libcamera"

inherit pkgconfig

do_configure[noexec] = "1"

do_compile() {
    ${CXX} ${CXXFLAGS} -std=c++17 ${LDFLAGS} capture.cpp \
        -o capture \
        $(pkg-config --cflags --libs libcamera) -lpthread
}

do_install() {
    install -m 755 -D ${S}/capture ${D}${bindir}/capture
}

FILES:${PN} = "${bindir}/capture"
