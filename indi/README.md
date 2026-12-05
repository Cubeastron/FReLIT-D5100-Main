# FReLIT D5100 Full Frame INDI driver

This native C++17/libusb driver exposes one INDI camera named **FReLIT D5100 Full Frame**. The executable is `indi_frelit_d5100_main`. At 1×1 it delivers the complete 4928 × 3264 active image as 14-bit RGGB samples in 16-bit FITS. INDI interface code `2` identifies the camera class.

Ubuntu/Debian prerequisites, USB rules, and KStars configuration are in the [installation guide](../docs/installation.md#common-linux-setup) ([简体中文](../docs/installation.zh-CN.md#linux-共用步骤)). It covers both [native Linux KStars](../docs/installation.md#native-kstars-on-linux) and [RDK X5 with KStars Flatpak](../docs/installation.md#rdk-x5-with-kstars-flatpak).

## Build and verify

From the repository root, build the driver, payload and USB diagnostic.

~~~sh
make -C indi
./indi/d5100_libusb_test --mock
~~~

Specify `INDI_PREFIX` when building against a user-local INDI installation. `make -C indi main` builds the driver and payload by themselves. `make -C indi install` and `make -C indi install-main` install the same driver, XML descriptor and payload.

To check device discovery without a camera, launch a separate INDI server.

~~~sh
FRELIT_MOCK=1 indiserver -p 7625 -u /tmp/frelit-d5100-mock "$PWD/indi/indi_frelit_d5100_main"
~~~

With the D5100 in M mode and its USB interface free, run the USB diagnostic for a 2.5-second test exposure.

~~~sh
./indi/d5100_libusb_test --live
~~~

The diagnostic reports frame dimensions and pixel levels, including the first and last row. Use `FRELIT_PAYLOAD` if the generated payload lives outside the standard search paths. For the diagnostic, `--payload /path/to/vcmos_d5100_main_raw14.bin` also works.

For the Flatpak build of KStars on RDK X5, follow the [host INDI and driver registration steps](../docs/installation.md#rdk-x5-with-kstars-flatpak). In Ekos, select **Local**, enable **Auto Connect**, and add the camera from **CCDs → Others**.
