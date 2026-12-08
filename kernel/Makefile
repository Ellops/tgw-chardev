obj-m += tgw_ring.o

ccflags-y += -I$(src)/../include -Wall -Wextra -Werror -Wno-unused-parameter

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
