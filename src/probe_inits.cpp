#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 3000;

int main() {
    fmt::println("=== init variants ===");

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println(stderr, "not found"); return 1; }

    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);
    libusb_claim_interface(handle, IFACE_NUM);

    // Try multiple init variants
    const uint8_t inits[][8] = {
        {0x05, 0x20},                                    // old xbox.go (2 bytes)
        {0x05, 0x20, 0x00, 0x10, 0x01},                  // kernel power_on (5 bytes)
        {0x05, 0x20, 0x01, 0x10, 0x01},                  // seq=1 variant
        {0x04, 0x20, 0x00, 0x10, 0x00},                  // GIP_CMD_IDENTIFY
    };

    for (auto& init : inits) {
        // Count non-zero/non-trailing bytes as length
        int len = 0;
        for (int i = 0; i < 8; ++i) {
            if (init[i] != 0 || (i < 7 && init[i+1] != 0)) len = i+1;
        }
        if (len == 0) continue;

        fmt::print("Init {}: ", len);
        for (int i = 0; i < len; ++i) fmt::print("{:02x} ", init[i]);

        int transferred = 0;
        int ret = libusb_interrupt_transfer(handle, EP_OUT,
            const_cast<uint8_t*>(init), len, &transferred, TIMEOUT_MS);
        fmt::print(" → OUT: {} ({}b) ", libusb_error_name(ret), transferred);

        // Read response
        uint8_t buf[64] = {};
        transferred = 0;
        ret = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf),
                                        &transferred, TIMEOUT_MS);
        if (ret == 0 && transferred > 0) {
            fmt::print(" IN: {}b cmd=0x{:02x} ", transferred, buf[0]);
            for (int i = 0; i < transferred; ++i) fmt::print("{:02x} ", buf[i]);
        } else {
            fmt::print(" IN: {}", libusb_error_name(ret));
        }
        fmt::println("");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
