KDIR  ?= /lib/modules/$(shell uname -r)/build
PWD   := $(shell pwd)

obj-m := alloc_bench.o
alloc_bench-objs := src/alloc_bench.o

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -A

.PHONY: all clean install
