#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>
#include <cstdio>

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
    fmt::println("=== Definitive GIP test ===");
    fmt::println("1. Init controller\n");
    fmt::println("2. Read loop: report EVERYTHING\n");
    fmt::println("3. Press buttons/sticks during test\n");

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

    // Step 1: SET_INTERFACE
    libusb_control_transfer(handle, 0x01, 0x0b, 0x0000, 0x0001, nullptr, 0, TIMEOUT_MS);

    // Step 2: Drain any pending
    for (int i = 0; i < 5; ++i) {
        uint8_t b[64] = {};
        int t = 0;
        int r = libusb_interrupt_transfer(handle, EP_IN, b, sizeof(b), &t, 50);
        if (r == 0 && t > 0)
            fmt::println("  Drain: cmd=0x{:02x} ({}b)", b[0], t);
        else break;
    }

    // Step 3: Send init
    auto out = [&](const uint8_t* d, int len) {
        int t = 0;
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(d), len, &t, TIMEOUT_MS);
    };
    uint8_t pwr[]  = {0x05, 0x20, 0x00, 0x01, 0x00};
    uint8_t led[]  = {0x0a, 0x20, 0x01, 0x03, 0x00, 0x01, 0x14};
    uint8_t auth[] = {0x06, 0x20, 0x02, 0x02, 0x01, 0x00};
    out(pwr, 5); out(led, 7); out(auth, 6);
    fmt::println("  Init sent: POWER + LED + AUTH");

    // Step 4: Continuous fast-read loop
    fmt::println("\n=== READ LOOP (20s) ===");
    fmt::println("MOVE STICKS and PRESS BUTTONS now!\n");

    int total = 0, inputs = 0, statuses = 0, last_btn = 0;
    auto t_start = std::chrono::steady_clock::now();

    for (int i = 0; i < 400; ++i) { // 400 × 50ms = 20s
        uint8_t buf[64] = {};
        int t = 0;
        int r = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf), &t, 50);

        if (r == 0 && t > 0) {
            total++;

            if (buf[0] == 0x20) {
                inputs++;
                uint16_t btn = buf[4] | (buf[5] << 8);
                uint8_t  lt  = buf[6];
                uint8_t  rt  = buf[7];
                int16_t  lx  = (int16_t)(buf[8] | (buf[9] << 8));
                int16_t  ly  = (int16_t)(buf[10] | (buf[11] << 8));
                int16_t  rx  = (int16_t)(buf[12] | (buf[13] << 8));
                int16_t  ry  = (int16_t)(buf[14] | (buf[15] << 8));

                if (btn != last_btn || (i % 10 == 0)) {
                    fmt::println("[{:4d}] INPUT {:3d}b btn=0x{:04x} "
                        "lt={:3d} rt={:3d} lx={:+5d} ly={:+5d} rx={:+5d} ry={:+5d}",
                        i, t, btn, lt, rt, lx, ly, rx, ry);
                    last_btn = btn;
                }
            } else if (buf[0] == 0x03) {
                statuses++;
                if (statuses <= 3 || statuses % 10 == 0)
                    fmt::println("[{:4d}] STATUS seq={}", i, buf[2]);
            } else {
                fmt::println("[{:4d}] CMD=0x{:02x} {}b", i, buf[0], t);
            }
        }
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - t_start).count();

    fmt::println("\n=== RESULTS ===");
    fmt::println("Duration: {}s", elapsed);
    fmt::println("Total packets: {}", total);
    fmt::println("  0x20 INPUT: {}", inputs);
    fmt::println("  0x03 STATUS: {}", statuses);
    fmt::println("  Other: {}", total - inputs - statuses);
    fmt::println("Rate: {:.1f} pkts/s", total / (float)elapsed);

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
