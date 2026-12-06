#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cerrno>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 100;

static void unbind_xpad() {
    FILE* f = fopen("/sys/bus/usb/drivers/xpad/unbind", "w");
    if (f) { fprintf(f, "%s", "1-1:1.0"); fclose(f); }
}

int main() {
    fmt::println("=== Sync GIP probe (fast-poll) ===");

    unbind_xpad();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println(stderr, "not found"); return 1; }
    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);
    libusb_claim_interface(handle, IFACE_NUM);

    auto out = [&](const uint8_t* d, int len) {
        int t = 0;
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(d), len, &t, TIMEOUT_MS);
    };

    auto read_fast = [&]() -> int {
        uint8_t buf[64] = {};
        int t = 0;
        int r = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf), &t, TIMEOUT_MS);
        if (r == 0 && t > 0) {
            fmt::print("  [{:3d}b] cmd=0x{:02x} fl=0x{:02x} seq={:3d} len={:2d}",
                t, buf[0], buf[1], buf[2], buf[3]);
            if (buf[0] == 0x20) {
                uint16_t btn = buf[4] | (buf[5] << 8);
                fmt::print(" INPUT btn=0x{:04x} lt={} rt={}", btn, buf[6], buf[7]);
            }
            fmt::println("");
            return buf[0];
        }
        return -1;
    };

    // Step 1: Submit IN read FIRST (sync - just reads whatever is pending)
    fmt::println("[1] Initial read (drain pending)...");
    for (int i = 0; i < 3; ++i) {
        int cmd = read_fast();
        if (cmd < 0) break;
    }

    // Step 2: Send kernel-mirror init 
    fmt::println("[2] Sending init...");
    uint8_t pwr[]  = {0x05, 0x20, 0x00, 0x01, 0x00};
    uint8_t led[]  = {0x0a, 0x20, 0x01, 0x03, 0x00, 0x01, 0x14};
    uint8_t auth[] = {0x06, 0x20, 0x02, 0x02, 0x01, 0x00};
    out(pwr, 5); out(led, 7); out(auth, 6);

    // Step 3: Fast-poll for responses (50ms timeout, many iterations)
    fmt::println("[3] Fast-poll for input reports...");
    int input_count = 0;
    int status_count = 0;
    for (int i = 0; i < 200; ++i) {
        int cmd = read_fast();
        if (cmd == 0x20) input_count++;
        else if (cmd == 0x03) status_count++;
        if (input_count >= 5) {
            fmt::println("  Got 5 input reports - streaming works!");
            break;
        }
    }

    fmt::println("\nSummary: {} input (0x20), {} status (0x03) in 200 polls ({}s)",
        input_count, status_count, (200 * TIMEOUT_MS) / 1000);

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
