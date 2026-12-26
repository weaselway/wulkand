obj-m := wulkan.o
KDIR ?= /root/wulkan/linux
KCC ?= gcc-13

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) CC=$(KCC) LOCALVERSION= modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) CC=$(KCC) clean
