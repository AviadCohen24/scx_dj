# Needs: clang, bpftool, Linux 6.12+ with CONFIG_SCHED_CLASS_EXT=y
ARCH := $(shell uname -m | sed 's/x86_64/x86/;s/aarch64/arm64/')

scx_dj.bpf.o: scx_dj.bpf.c scx
	clang -O2 -g -target bpf -Wno-missing-declarations -D__TARGET_ARCH_$(ARCH) -Iscx/scheds/vmlinux/arch/$(ARCH) -Iscx/scheds/include -c $< -o $@

scx:
	git clone --depth 1 https://github.com/sched-ext/scx

start: scx_dj.bpf.o
	sudo bpftool struct_ops register scx_dj.bpf.o /sys/fs/bpf/scx_dj
	@sleep 1; echo "sched_ext: $$(cat /sys/kernel/sched_ext/state)"; sudo dmesg | grep sched_ext | tail -2

stop:
	sudo rm -rf /sys/fs/bpf/scx_dj

clean:
	rm -f scx_dj.bpf.o

.PHONY: start stop clean
