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
constexpr int      IFACE_AUDIO = 1;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 1000;

static void unbind_xpad() {
    FILE* f = fopen("/sys/bus/usb/drivers/xpad/unbind", "w");
    if (f) { fprintf(f, "%s", "1-1:1.0"); fclose(f); }
}

// USB standard request codes
constexpr uint8_t REQ_SET_INTERFACE = 0x0b;

static int set_interface(libusb_device_handle* handle, int iface_num, int alt_setting) {
    // bmRequestType: 0x01 = Host-to-Device, Standard, Interface
    return libusb_control_transfer(handle,
        0x01,           // bmRequestType
        REQ_SET_INTERFACE, // bRequest
        alt_setting,    // wValue: alternate setting
        iface_num,      // wIndex: interface number
        nullptr, 0,     // data, length
        TIMEOUT_MS);
}

int main() {
    fmt::println("=== xpad-gip stream ===");
    fmt::println("Init with SET_INTERFACE + kernel sequence\n");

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

    // Step 1: SET_INTERFACE on audio iface (like kernel does)
    fmt::println("[1] SET_INTERFACE iface 1 alt 0...");
    int ret = set_interface(handle, IFACE_AUDIO, 0);
    fmt::println("  control_transfer: {} ({})", ret, libusb_error_name(ret));

    // Step 2: Quick drain
    fmt::println("[2] Drain any pending data...");
    for (int i = 0; i < 5; ++i) {
        uint8_t b[64] = {};
        int t = 0;
        int r = libusb_interrupt_transfer(handle, EP_IN, b, sizeof(b), &t, 100);
        if (r == 0 && t > 0) {
            fmt::println("  drain {}: {}b cmd=0x{:02x}", i, t, b[0]);
        } else break;
    }

    // Step 3: Kernel-mirror init: POWER + LED + AUTH
    fmt::println("[3] Sending init packets...");
    auto out = [&](const uint8_t* data, int len, const char* label) {
        int t = 0;
        libusb_interrupt_transfer(handle, EP_OUT, const_cast<uint8_t*>(data), len, &t, TIMEOUT_MS);
        fmt::println("  {} sent ({}b)", label, t);
    };

    uint8_t pwr[]  = {0x05, 0x20, 0x00, 0x01, 0x00};
    uint8_t led[]  = {0x0a, 0x20, 0x01, 0x03, 0x00, 0x01, 0x14};
    uint8_t auth[] = {0x06, 0x20, 0x02, 0x02, 0x01, 0x00};
    out(pwr, 5, "POWER");
    out(led, 7, "LED");
    out(auth, 6, "AUTH");

    // Step 4: Continuous read
    fmt::println("\n[4] Reading input reports (30s)...");
    fmt::println("    MOVE STICKS and PRESS BUTTONS to see reports!\n");

    int count = 0;
    int input_count = 0;
    auto t_start = std::chrono::steady_clock::now();

    while (true) {
        auto elapsed = std::chrono::steady_clock::now() - t_start;
        if (elapsed > std::chrono::seconds(30)) {
            fmt::println("\n[Timeout] 30s elapsed. Got {} 0x20 reports total.", input_count);
            break;
        }

        uint8_t buf[64] = {};
        int t = 0;
        int r = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf), &t, 1000);

        if (r == 0 && t > 0) {
            count++;
            if (buf[0] == 0x20) {
                input_count++;
                uint16_t btn = buf[4] | (buf[5] << 8);
                uint8_t  lt  = buf[6];
                uint8_t  rt  = buf[7];
                int16_t  lx  = (int16_t)(buf[8] | (buf[9] << 8));
                int16_t  ly  = (int16_t)(buf[10] | (buf[11] << 8));
                int16_t  rx  = (int16_t)(buf[12] | (buf[13] << 8));
                int16_t  ry  = (int16_t)(buf[14] | (buf[15] << 8));

                fmt::println("[{:4d}] INPUT btns=0x{:04x} lt={:3d} rt={:3d} "
                    "lx={:+5d} ly={:+5d} rx={:+5d} ry={:+5d}",
                    count, btn, lt, rt, lx, ly, rx, ry);
                if (input_count >= 10) {
                    fmt::println("  (got 10+ input reports — streaming works!)");
                }
            } else if (buf[0] == 0x03) {
                // STATUS: just count silently, print every 5th
                if (count % 5 == 1)
                    fmt::println("[{:4d}] STATUS {}b seq=0x{:02x}{:02x}",
                        count, t, buf[3] & 0x0f, buf[2]);
            } else {
                fmt::println("[{:4d}] CMD=0x{:02x} {}b", count, buf[0], t);
            }
        } else if (r == LIBUSB_ERROR_TIMEOUT) {
            if (count > 0 && count % 5 == 0)
                fmt::println("  (idle — no data for 1s, count={})", count);
        } else {
            fmt::println("[{:4d}] ERROR: {}", count, libusb_error_name(r));
        }
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
