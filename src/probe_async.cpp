#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>
#include <cstdio>
#include <atomic>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 1000;

static void unbind_xpad() {
    FILE* f = fopen("/sys/bus/usb/drivers/xpad/unbind", "w");
    if (f) { fprintf(f, "%s", "1-1:1.0"); fclose(f); }
}

int main() {
    fmt::println("=== Threaded GIP probe ===");
    fmt::println("Reader thread + main thread init\n");

    unbind_xpad();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println("not found"); return 1; }
    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);
    libusb_claim_interface(handle, IFACE_NUM);

    // Launch reader thread
    int input_count = 0;
    int poll_count = 0;
    std::atomic<bool> streaming{false};
    std::atomic<bool> reader_done{false};

    auto reader = [&]() {
        fmt::println("[Reader] Started\n");
        while (!reader_done && input_count < 10) {
            uint8_t buf[64] = {};
            int t = 0;
            int r = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf), &t, 50);
            if (r == 0 && t > 0) {
                poll_count++;
                if (buf[0] == 0x20) {
                    input_count++;
                    uint16_t btn = buf[4] | (buf[5] << 8);
                    fmt::println("  RD[{}] INPUT {}b btn=0x{:04x} lt={} rt={}",
                        input_count, t, btn, buf[6], buf[7]);
                    streaming = true;
                } else if (buf[0] == 0x03) {
                    // Status — print every 10th
                    if (poll_count % 10 == 0)
                        fmt::println("  RD STATUS seq={}", buf[2]);
                } else {
                    fmt::println("  RD CMD=0x{:02x} {}b", buf[0], t);
                }
            }
            // r == TIMEOUT is silent
        }
        if (input_count >= 10)
            fmt::println("[Reader] Got 10 inputs — streaming confirmed!");
        else
            fmt::println("[Reader] Exiting ({} inputs)", input_count);
    };

    std::thread reader_thread(reader);

    // Give reader a moment to start
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Now send init from main thread
    fmt::println("[Main] SET_INTERFACE iface 1...");
    libusb_control_transfer(handle, 0x01, 0x0b, 0x0000, 0x0001, nullptr, 0, TIMEOUT_MS);

    fmt::println("[Main] Sending init packets...\n");
    {
        uint8_t pwr[]  = {0x05, 0x20, 0x00, 0x01, 0x00};
        uint8_t led[]  = {0x0a, 0x20, 0x01, 0x03, 0x00, 0x01, 0x14};
        uint8_t auth[] = {0x06, 0x20, 0x02, 0x02, 0x01, 0x00};
        int t = 0;
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(pwr), 5, &t, TIMEOUT_MS);
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(led), 7, &t, TIMEOUT_MS);
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(auth), 6, &t, TIMEOUT_MS);
    }

    // Wait for streaming with timeout
    fmt::println("[Main] Waiting for input reports (10s)...\n");
    auto start = std::chrono::steady_clock::now();
    while (!streaming) {
        auto elapsed = std::chrono::steady_clock::now() - start;
        if (elapsed > std::chrono::seconds(10)) {
            fmt::println("[Main] Timeout — no input reports");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Give reader more time to accumulate reports
    if (streaming) {
        fmt::println("[Main] Streaming detected! Waiting for more reports...\n");
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }

    reader_done = true;
    reader_thread.join();

    fmt::println("\nDone. {} polls, {} input (0x20) reports.", poll_count, input_count);

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
