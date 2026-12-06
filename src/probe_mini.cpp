#include <libusb-1.0/libusb.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fmt/core.h>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr int      TIMEOUT_MS = 2000;

int main() {
    fmt::println("Probing...");

    libusb_context* ctx = nullptr;
    int ret = libusb_init(&ctx);
    fmt::println("libusb_init: {}", libusb_error_name(ret));

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) {
        fmt::println(stderr, "open failed");
        libusb_exit(ctx);
        return 1;
    }
    fmt::println("device opened");

    int active = libusb_kernel_driver_active(handle, IFACE_NUM);
    fmt::println("kernel_driver_active: {}", active);
    if (active == 1) {
        ret = libusb_detach_kernel_driver(handle, IFACE_NUM);
        fmt::println("detach: {}", libusb_error_name(ret));
    }

    ret = libusb_claim_interface(handle, IFACE_NUM);
    fmt::println("claim: {}", libusb_error_name(ret));

    for (int round = 0; round < 5; ++round) {
        uint8_t buf[64] = {};
        int transferred = 0;
        ret = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf), &transferred, TIMEOUT_MS);
        fmt::println("[{}] {} ({} bytes): ", round, libusb_error_name(ret), transferred);
        fmt::print("     ");
        for (int i = 0; i < transferred; ++i)
            fmt::print("{:02x} ", buf[i]);
        fmt::println("");
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
