#include <libusb.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>

#include "core/SyncLink.hpp"
#include "i18n/I18n.hpp"

namespace dp {
namespace {
using namespace std::chrono_literals;
constexpr int chunk = 16 * 1024;  // Android's accessory read buffer
constexpr unsigned poll_ms = 200;

void check(int status) {
    if (status == LIBUSB_ERROR_ACCESS) {
        throw SyncFailure{tr("sync.usb.access")};
    }
    if (status < 0) {
        throw SyncFailure{"USB: " + std::string(libusb_error_name(status))};
    }
}

void check_cancel(const std::atomic<bool>& cancel) {
    if (cancel.load()) {
        throw SyncFailure{tr("sync.cancelled"), true};
    }
}

struct Devices {
    libusb_device** list = nullptr;
    ssize_t count;
    explicit Devices(libusb_context* ctx) : count(libusb_get_device_list(ctx, &list)) {
        check(count);
    }
    ~Devices() { libusb_free_device_list(list, 1); }
};

using Config = std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)>;
Config config(libusb_device* device) {
    libusb_config_descriptor* raw = nullptr;
    libusb_get_active_config_descriptor(device, &raw);
    return Config(raw, libusb_free_config_descriptor);
}

bool maybe_phone(libusb_device* device) {
    auto cfg = config(device);
    if (!cfg) {
        return false;
    }
    for (int i = 0; i < cfg->bNumInterfaces; ++i) {
        const auto& iface = cfg->interface[i];
        for (int j = 0; j < iface.num_altsetting; ++j) {
            const auto cls = iface.altsetting[j].bInterfaceClass;
            if (cls == LIBUSB_CLASS_IMAGE || cls == LIBUSB_CLASS_VENDOR_SPEC) {
                return true;
            }
        }
    }
    return false;
}

bool accessory(libusb_device* device) {
    libusb_device_descriptor desc{};
    return libusb_get_device_descriptor(device, &desc) == 0 && desc.idVendor == 0x18d1 &&
           (desc.idProduct == 0x2d00 || desc.idProduct == 0x2d01 || desc.idProduct == 0x2d04 ||
            desc.idProduct == 0x2d05);
}

class UsbLink final : public SyncLink {
   public:
    explicit UsbLink(const std::atomic<bool>& cancel) : cancel_(cancel) {
        check(libusb_init(&ctx));
    }
    ~UsbLink() override {
        if (claimed_) {
            libusb_release_interface(handle_, 0);
        }
        if (handle_) {
            libusb_close(handle_);
        }
        libusb_exit(ctx);
    }
    void claim(libusb_device* device) {
        auto cfg = config(device);
        if (cfg && cfg->bNumInterfaces && cfg->interface[0].num_altsetting) {
            const auto& iface = cfg->interface[0].altsetting[0];
            if (iface.bInterfaceNumber == 0) {
                for (int i = 0; i < iface.bNumEndpoints; ++i) {
                    const auto& ep = iface.endpoint[i];
                    if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) !=
                        LIBUSB_TRANSFER_TYPE_BULK) {
                        continue;
                    }
                    if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                        in_ = ep.bEndpointAddress;
                    } else {
                        out_ = ep.bEndpointAddress;
                        packet_ = ep.wMaxPacketSize;
                    }
                }
            }
        }
        if (!in_ || !out_ || !packet_) {
            throw SyncFailure{tr("sync.usb.interface")};
        }
        check(libusb_open(device, &handle_));
        libusb_set_auto_detach_kernel_driver(handle_, 1);
        check(libusb_claim_interface(handle_, 0));
        claimed_ = true;
    }
    size_t read(uint8_t* data, size_t size) override {
        int n = 0;
        int rc =
            libusb_bulk_transfer(handle_, in_, data, std::min<size_t>(size, chunk), &n, poll_ms);
        if (rc != LIBUSB_ERROR_TIMEOUT) {
            check(rc);
        }
        return n;
    }
    void write(const uint8_t* data, size_t size) override {
        auto deadline = std::chrono::steady_clock::now() + 60s;
        while (size) {
            check_cancel(cancel_);
            const int len = std::min<size_t>(size, chunk);
            int n = 0;
            int rc =
                libusb_bulk_transfer(handle_, out_, const_cast<uint8_t*>(data), len, &n, poll_ms);
            if (rc != LIBUSB_ERROR_TIMEOUT) {
                check(rc);
            }
            if (n == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    throw SyncFailure{tr("sync.usb.timeout")};
                }
                continue;
            }
            data += n;
            size -= n;
            deadline = std::chrono::steady_clock::now() + 60s;
            // End a short Android read that otherwise ends on a packet boundary.
            if (n < chunk && n % packet_ == 0) {
                int ignored = 0;
                check(libusb_bulk_transfer(handle_, out_, nullptr, 0, &ignored, 1000));
            }
        }
    }
    libusb_context* ctx = nullptr;

   private:
    const std::atomic<bool>& cancel_;
    libusb_device_handle* handle_ = nullptr;
    bool claimed_ = false;
    uint8_t in_ = 0, out_ = 0;
    unsigned packet_ = 0;
};

void start(libusb_device_handle* handle, const std::atomic<bool>& cancel) {
    const char* fields[] = {"DreamPlayer",
                            "DreamPlayerSync",
                            "Dream Player library sync",
                            "1",
                            "https://github.com/ksimilikon/rs_dream_player",
                            ""};
    for (unsigned i = 0; i < std::size(fields); ++i) {
        check_cancel(cancel);
        const int len = std::strlen(fields[i]) + 1;
        auto* data = reinterpret_cast<unsigned char*>(const_cast<char*>(fields[i]));
        int rc = libusb_control_transfer(handle, 0x40, 52, 0, i, data, len, 1000);
        check(rc);
        if (rc != len) {
            throw SyncFailure{tr("sync.usb.handshake")};
        }
    }
    check_cancel(cancel);
    check(libusb_control_transfer(handle, 0x40, 53, 0, 0, nullptr, 0, 1000));
}

struct Port {
    uint8_t bus;
    std::array<uint8_t, 8> path{};
    explicit Port(libusb_device* dev) : bus(libusb_get_bus_number(dev)) {
        check(libusb_get_port_numbers(dev, path.data(), path.size()));
    }
    bool operator==(const Port&) const = default;
};
}  // namespace

std::unique_ptr<SyncLink> open_accessory(const std::atomic<bool>& cancel,
                                         const std::function<void(std::string)>& info) {
    auto link = std::make_unique<UsbLink>(cancel);
    Devices devices(link->ctx);
    for (ssize_t i = 0; i < devices.count; ++i) {
        if (accessory(devices.list[i])) {
            link->claim(devices.list[i]);
            return link;
        }
    }
    bool denied = false;
    for (ssize_t i = 0; i < devices.count; ++i) {
        check_cancel(cancel);
        auto* dev = devices.list[i];
        if (!maybe_phone(dev)) {
            continue;
        }
        libusb_device_handle* raw = nullptr;
        int rc = libusb_open(dev, &raw);
        if (rc == LIBUSB_ERROR_ACCESS) {
            denied = true;
        }
        if (rc < 0) {
            continue;
        }
        std::unique_ptr<libusb_device_handle, decltype(&libusb_close)> handle(raw, libusb_close);
        uint8_t version[2]{};
        rc = libusb_control_transfer(raw, 0xc0, 51, 0, 0, version, sizeof version, 1000);
        if (rc != 2 || (!version[0] && !version[1])) {
            continue;
        }
        Port port(dev);
        start(raw, cancel);
        handle.reset();
        info(tr("sync.usb.confirm"));
        auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            check_cancel(cancel);
            Devices current(link->ctx);
            for (ssize_t j = 0; j < current.count; ++j) {
                auto* next = current.list[j];
                if (accessory(next) && Port(next) == port) {
                    link->claim(next);
                    return link;
                }
            }
            std::this_thread::sleep_for(200ms);
        }
        throw SyncFailure{tr("sync.usb.reconnect")};
    }
    throw SyncFailure{tr(denied ? "sync.usb.access" : "sync.usb.missing")};
}
}  // namespace dp
