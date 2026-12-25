#pragma once
#include "d5100_ptp_usb.h"

#include <cerrno>
#include <cstring>
#include <linux/usbdevice_fs.h>
#include <string>
#include <sys/ioctl.h>

extern "C" uint32_t frelit_shutter(double, double*, uint32_t*);
extern "C" uint32_t frelit_gain(int);
extern "C" double frelit_temperature(uint32_t);
extern "C" bool frelit_unpack(const uint8_t*, size_t, size_t, size_t, size_t, uint16_t*, size_t);

// A borrowed Android USB connection. UsbDeviceConnection owns both the fd and interface.
class AndroidUsbTransport final : public frelit::UsbBulkTransport {
public:
    AndroidUsbTransport(int fd, uint8_t ep_in, uint8_t ep_out, uint16_t pkt_in, uint16_t pkt_out)
        : fd_(fd), ep_in_(ep_in), ep_out_(ep_out), pkt_in_(pkt_in), pkt_out_(pkt_out) {}

    bool Open(std::string& error) override {
        if (fd_ < 0 || ep_in_ == 0 || ep_out_ == 0) {
            error = "Invalid Android USB descriptor or endpoints";
            return false;
        }
        return true;
    }

    void Close() override {}

    bool BulkOut(const uint8_t* data, size_t len, int timeout_ms,
                 size_t& transferred, std::string& error) override {
        return BulkTransfer(ep_out_, const_cast<uint8_t*>(data), len, timeout_ms, transferred, error);
    }

    bool BulkIn(uint8_t* data, size_t len, int timeout_ms,
                size_t& transferred, std::string& error) override {
        return BulkTransfer(ep_in_, data, len, timeout_ms, transferred, error);
    }

    void ClearHalt() override {
        if (fd_ < 0) return;
        unsigned int ep = ep_in_;
        ioctl(fd_, USBDEVFS_CLEAR_HALT, &ep);
        ep = ep_out_;
        ioctl(fd_, USBDEVFS_CLEAR_HALT, &ep);
    }

    uint16_t MaxPacketIn() const override { return pkt_in_; }
    uint16_t MaxPacketOut() const override { return pkt_out_; }

private:
    bool BulkTransfer(uint8_t ep, uint8_t* data, size_t len, int timeout_ms,
                      size_t& transferred, std::string& error) {
        if (fd_ < 0 || (ep != ep_in_ && ep != ep_out_)) {
            error = "Invalid Android USB endpoint";
            return false;
        }
        // usbfs on Android may reject 64 KiB requests with ENOMEM. The transport
        // already loops on partial transfers, including header + data transactions.
        unsigned size = len > 16384 ? 16384 : static_cast<unsigned>(len);
        usbdevfs_bulktransfer transfer{ep, size, static_cast<unsigned>(timeout_ms), data};
        int n = ioctl(fd_, USBDEVFS_BULK, &transfer);
        if (n < 0 && errno == ENOMEM && size > 4096) {
            transfer.len = 4096;
            n = ioctl(fd_, USBDEVFS_BULK, &transfer);
        }
        if (n < 0) {
            error = std::string("Android USB bulk transfer failed: ") + std::strerror(errno);
            return false;
        }
        transferred = static_cast<size_t>(n);
        return true;
    }

    int fd_;
    uint8_t ep_in_;
    uint8_t ep_out_;
    uint16_t pkt_in_;
    uint16_t pkt_out_;
};
