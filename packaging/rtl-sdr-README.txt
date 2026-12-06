rtl-sdr tools (rtl_tcp) for Windows
===================================

rtl_tcp.exe serves an RTL-SDR dongle's samples to inmarsat-rx over the network (here, on this
PC only: 127.0.0.1). run-alphasat-stdc.bat starts it for you.

The dongle needs the WinUSB driver, installed once with Zadig (https://zadig.akeo.ie):
Options > List All Devices, "Bulk-In, Interface (Interface 0)", WinUSB, Replace Driver.

These are unmodified binaries from MSYS2's UCRT64 packages:
  rtl_tcp.exe, librtlsdr.dll   rtl-sdr  (osmocom), GNU General Public License v2 or later
                               source: https://gitea.osmocom.org/sdr/rtl-sdr (licence: COPYING-rtl-sdr.txt)
  libusb-1.0.dll               libusb, GNU Lesser General Public License v2.1 or later
                               source: https://github.com/libusb/libusb (licence: COPYING-libusb.txt)
  libwinpthread-1.dll          mingw-w64 winpthreads (licence: COPYING-winpthreads.txt)
                               source: https://www.mingw-w64.org
Package versions: see VERSIONS.txt. MSYS2 package sources: https://github.com/msys2/MINGW-packages
