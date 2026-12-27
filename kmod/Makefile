obj-m := wulkan.o
wulkan-y := wulkan_drv.o wulkan_kms.o wulkan_presenter.o
# a built kernel tree; CC=... picks the compiler it was built with
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
