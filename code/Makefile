# disp_aux.ko 由 5 个源文件组成
obj-m := disp_aux.o
disp_aux-y := main.o drm.o ui.o mem.o input.o esp.o

ccflags-y += -Oz -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-stack-protector
KDIR ?= /opt/ddk/kdir/android14-6.1

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
