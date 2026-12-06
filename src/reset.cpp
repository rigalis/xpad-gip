#include <libusb-1.0/libusb.h>
#include <cstdio>
#include <thread>
#include <chrono>

int main() {
    libusb_context* ctx;
    libusb_init(&ctx);

    libusb_device** devs;
    ssize_t cnt = libusb_get_device_list(ctx, &devs);
    if (cnt < 0) return 1;

    for (ssize_t i = 0; i < cnt; ++i) {
        libusb_device* d = devs[i];
        libusb_device_descriptor desc;
        libusb_get_device_descriptor(d, &desc);
        if (desc.idVendor == 0x03f0 && desc.idProduct == 0x07a0) {
            uint8_t bus = libusb_get_bus_number(d);
            uint8_t addr = libusb_get_device_address(d);
            printf("Found controller at bus %d addr %d\n", bus, addr);

            libusb_device_handle* h;
            int r = libusb_open(d, &h);
            if (r == 0) {
                printf("Resetting...\n");
                r = libusb_reset_device(h);
                printf("Reset result: %d (%s)\n", r, libusb_error_name(r));
                libusb_close(h);
            } else {
                printf("Open failed: %s\n", libusb_error_name(r));
            }
        }
    }

    libusb_free_device_list(devs, 1);
    libusb_exit(ctx);
    return 0;
}
