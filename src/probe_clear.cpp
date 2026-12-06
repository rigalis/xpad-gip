#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 1000;

int main() {
    fmt::println("=== GIP: identify + power_on -> input reports ===");

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println(stderr, "not found"); return 1; }

    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);
    libusb_claim_interface(handle, IFACE_NUM);

    auto out = [&](const uint8_t* data, int len) {
        int t = 0;
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(data), len, &t, TIMEOUT_MS);
    };

    // Send identify
    fmt::println("[1] Identify...");
    uint8_t id[] = {0x04, 0x20, 0x00, 0x10, 0x00};
    out(id, sizeof(id));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Drain all identify response data
    fmt::println("[2] Draining identify responses...");
    int drained = 0;
    for (int i = 0; i < 50; ++i) {
        uint8_t b[64] = {};
        int t = 0;
        int ret = libusb_interrupt_transfer(handle, EP_IN, b, sizeof(b), &t, 200);
        if (ret == 0 && t > 0) {
            drained++;
            if (drained <= 3)
                fmt::println("  drain {}: {}b cmd=0x{:02x} flags=0x{:02x}", drained, t, b[0], b[1]);
        } else break;
    }
    fmt::println("  drained {} packets", drained);

    // Send power-on
    fmt::println("[3] Power-on init...");
    uint8_t po[] = {0x05, 0x20, 0x00, 0x10, 0x01};
    out(po, sizeof(po));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Read loop - look for 0x20
    fmt::println("[4] Reading for 0x20 input reports... (press buttons!)");
    for (int i = 0; i < 40; ++i) {
        uint8_t b[64] = {};
        int t = 0;
        int ret = libusb_interrupt_transfer(handle, EP_IN, b, sizeof(b), &t, TIMEOUT_MS);
        if (ret == 0 && t > 0) {
            fmt::print("  [{:2d}] {}b cmd=0x{:02x}: ", i, t, b[0]);
            for (int j = 0; j < t && j < 20; ++j) fmt::print("{:02x} ", b[j]);
            if (t > 20) fmt::print("...");
            if (b[0] == 0x20) fmt::print(" <<< INPUT");
            fmt::println("");
            if (b[0] == 0x20) break;
        }
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
