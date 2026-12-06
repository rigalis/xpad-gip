#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <thread>
#include <chrono>

constexpr uint16_t VENDOR_ID  = 0x03f0;
constexpr uint16_t PRODUCT_ID = 0x07a0;
constexpr int      IFACE_NUM  = 0;
constexpr uint8_t  EP_IN      = 0x81;
constexpr uint8_t  EP_OUT     = 0x01;
constexpr int      TIMEOUT_MS = 2000;

int main() {
    fmt::println("=== Full GIP handshake ===");

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_ERROR);

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!handle) { fmt::println(stderr, "not found"); return 1; }

    if (libusb_kernel_driver_active(handle, IFACE_NUM) == 1)
        libusb_detach_kernel_driver(handle, IFACE_NUM);
    libusb_claim_interface(handle, IFACE_NUM);

    auto out = [&](const uint8_t* data, int len) -> bool {
        int transferred = 0;
        int ret = libusb_interrupt_transfer(handle, EP_OUT,
            const_cast<uint8_t*>(data), len, &transferred, TIMEOUT_MS);
        fmt::println("  OUT[{}b]: {} ({}b transferred)", len, libusb_error_name(ret), transferred);
        return ret == 0;
    };

    auto in = [&]() -> int {
        uint8_t buf[64] = {};
        int transferred = 0;
        int ret = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf),
                                            &transferred, TIMEOUT_MS);
        if (ret == 0 && transferred > 0) {
            fmt::print("  IN[{}b]: ", transferred);
            for (int i = 0; i < transferred; ++i) fmt::print("{:02x} ", buf[i]);
            fmt::println("");
            return buf[0];
        } else {
            fmt::println("  IN: {}", libusb_error_name(ret));
            return -1;
        }
    };

    // Step 1: Identify
    fmt::println("[1] GIP_CMD_IDENTIFY");
    const uint8_t identify[] = {0x04, 0x20, 0x00, 0x10, 0x00};
    out(identify, sizeof(identify));
    in();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Step 2: Power on
    fmt::println("[2] GIP_CMD_POWER (xboxone_power_on)");
    const uint8_t power_on[] = {0x05, 0x20, 0x00, 0x10, 0x01};
    out(power_on, sizeof(power_on));
    // Might get an ack or not
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Step 3: Read loop - look for 0x20 input reports
    fmt::println("[3] Reading for input reports... (press buttons/move sticks)");
    for (int i = 0; i < 30; ++i) {
        uint8_t buf[64] = {};
        int transferred = 0;
        int ret = libusb_interrupt_transfer(handle, EP_IN, buf, sizeof(buf),
                                            &transferred, 1000);
        if (ret == 0 && transferred > 0) {
            fmt::print("  [{:2d}] {}b: ", i, transferred);
            for (int j = 0; j < transferred; ++j) fmt::print("{:02x} ", buf[j]);

            if (buf[0] == 0x20 && transferred >= 18) {
                uint16_t btn = buf[4] | (buf[5] << 8);
                uint16_t lt  = buf[6] | (buf[7] << 8);
                uint16_t rt  = buf[8] | (buf[9] << 8);
                int16_t  lx  = (int16_t)(buf[10] | (buf[11] << 8));
                int16_t  ly  = (int16_t)(buf[12] | (buf[13] << 8));
                int16_t  rx  = (int16_t)(buf[14] | (buf[15] << 8));
                int16_t  ry  = (int16_t)(buf[16] | (buf[17] << 8));
                fmt::print(" <<< INPUT btn=0x{:04x} lt={} rt={} lx={} ly={} rx={} ry={}",
                    btn, lt, rt, lx, ly, rx, ry);
            } else {
                fmt::print(" (cmd=0x{:02x})", buf[0]);
            }
            fmt::println("");

            if (buf[0] == 0x20) break;  // got input report
        } else if (ret == LIBUSB_ERROR_TIMEOUT) {
            // silent
        }
    }

    libusb_release_interface(handle, IFACE_NUM);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}
