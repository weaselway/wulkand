obj-m := wulkan.o
wulkan-y := wulkan_drv.o wulkan_gem.o wulkan_kms.o wulkan_presenter.o
KDIR ?= /root/wulkan/linux
KCC ?= gcc-13

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) CC=$(KCC) LOCALVERSION= modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) CC=$(KCC) clean
