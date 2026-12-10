obj-m += vfs7xxx-pwr.o

KDIR ?= /home/duanjb666/g9209-mainline-port/src/g9209-inst-build

all:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- clean
