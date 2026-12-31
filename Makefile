PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
CFLAGS += -Wall -Os
all: saves-usb.elf
saves-usb.o: saves-usb.c page.html
saves-usb.elf: saves-usb.o
	$(CC) -o $@ saves-usb.o
clean:
	rm -f *.o saves-usb.elf
