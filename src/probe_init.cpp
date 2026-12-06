#include <libusb-1.0/libusb.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fmt/core.h>
#include <thread>
#include <chrono>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 2000;

// GIP init packet from xpad.c: xboxone_power_on[]
const uint8_t GIP_POWER_ON[] = {
    0x05,       // GIP_CMD_POWER
    0x20,       // GIP_OPT_INTERNAL
    0x00,       // sequence lo
    0x10,       // (payload_len=1) << 4
    0x01,       // GIP_PWR_ON
};

int main() {
    fmt::println("=== xpad-gip init probe ===");

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println(stderr, "FATAL: device not found"); return 1; }
    fmt::println("device opened");

    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);

    libusb_claim_interface(handle, IFACE_NUM);

    // Send init packet to OUT endpoint
    fmt::println("Sending GIP init packet:");
    for (auto b : GIP_POWER_ON) fmt::print("{:02x} ", b);
    fmt::println("");

    int transferred = 0;
    int ret = libusb_interrupt_transfer(handle, EP_OUT,
        const_cast<uint8_t*>(GIP_POWER_ON), sizeof(GIP_POWER_ON),
        &transferred, TIMEOUT_MS);
    fmt::println("OUT transfer: {} ({} bytes)", libusb_error_name(ret), transferred);

    // Now try reading — should get 0x20 reports
    for (int i = 0; i < 20; ++i) {
        uint8_t buf[64] = {};
        transferred = 0;
        ret = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf),
                                        &transferred, TIMEOUT_MS);

        if (ret == 0 && transferred > 0) {
            fmt::print("[{}] {} bytes: ", i, transferred);
            for (int j = 0; j < transferred; ++j)
                fmt::print("{:02x} ", buf[j]);
            fmt::println("  (cmd=0x{:02x})", buf[0]);

            if (buf[0] == 0x20) {
                fmt::println("  ^^^ INPUT REPORT! Decoding...");
                // Inline decode of bytes 4-17
                uint16_t btn = buf[4] | (buf[5] << 8);
                uint16_t lt  = buf[6] | (buf[7] << 8);
                uint16_t rt  = buf[8] | (buf[9] << 8);
                int16_t  lx  = (int16_t)(buf[10] | (buf[11] << 8));
                int16_t  ly  = (int16_t)(buf[12] | (buf[13] << 8));
                int16_t  rx  = (int16_t)(buf[14] | (buf[15] << 8));
                int16_t  ry  = (int16_t)(buf[16] | (buf[17] << 8));
                fmt::println("  buttons=0x{:04x} lt={} rt={} lx={} ly={} rx={} ry={}",
                    btn, lt, rt, lx, ly, rx, ry);
                fmt::println("  -> Move sticks / press buttons!");
                break;
            }
        } else if (ret == LIBUSB_ERROR_TIMEOUT) {
            fmt::println("[{}] timeout", i);
        } else {
            fmt::println("[{}] error: {}", i, libusb_error_name(ret));
            break;
        }
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
