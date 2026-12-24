#pragma once
#include <cerrno>
#include <cstring>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>

extern "C" uint32_t frelit_shutter(double, double*, uint32_t*);
extern "C" uint32_t frelit_gain(int);
extern "C" double frelit_temperature(uint32_t);
extern "C" bool frelit_unpack(const uint8_t*, size_t, size_t, size_t, size_t, uint16_t*, size_t);

// A borrowed Android USB connection. UsbDeviceConnection owns both the fd and interface.
struct libusb_device_handle {
    int fd;
    uint8_t in, out;
    uint16_t inPacket, outPacket;
};
using libusb_error = int;
static const char* libusb_strerror(int rc) { return strerror(-rc); }
static int libusb_bulk_transfer(libusb_device_handle* port, unsigned char ep, unsigned char* data,
                                int length, int* actual, unsigned timeout) {
    if (!port || (ep != port->in && ep != port->out) || length < 0) return -EINVAL;
    // usbfs on Android may reject 64 KiB requests with ENOMEM. The transport
    // already loops on partial transfers, including header + data transactions.
    unsigned size = length > 16384 ? 16384 : static_cast<unsigned>(length);
    usbdevfs_bulktransfer transfer{ep, size, timeout, data};
    int n = ioctl(port->fd, USBDEVFS_BULK, &transfer);
    if (n < 0 && errno == ENOMEM && size > 4096) {
        transfer.len = 4096;
        n = ioctl(port->fd, USBDEVFS_BULK, &transfer);
    }
    if (n < 0) return -errno;
    *actual = n;
    return 0;
}
