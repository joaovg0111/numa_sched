# Makefile for scx_numa (self-contained, no scx repo needed)
#
#   make topo && ./topo_tool     # topology only, no BPF toolchain needed
#   make check-kfuncs            # verify sched_ext kfuncs exist in this kernel
#
#   make                         # build ./scx_numa
#   sudo ./scx_numa -p <tgid>    # or -a, see -h
#
# Dependencies (Debian/Ubuntu):
#   apt install clang llvm libbpf-dev libnuma-dev libelf-dev zlib1g-dev \
#               linux-tools-common linux-tools-$(uname -r)   # bpftool

BUILD_DIR := build

CLANG   ?= clang
BPFTOOL ?= bpftool
CC      ?= gcc

ARCH := $(shell uname -m | sed -e 's/x86_64/x86/' -e 's/aarch64/arm64/' \
                               -e 's/ppc64le/powerpc/' -e 's/riscv64/riscv/' \
                               -e 's/loongarch64/loongarch/')

VMLINUX_H  := $(BUILD_DIR)/vmlinux.h
BPF_OBJ    := $(BUILD_DIR)/scx_numa.bpf.o
BPF_LINKED := $(BUILD_DIR)/scx_numa.bpf.linked.o
SKEL_H     := $(BUILD_DIR)/scx_numa.bpf.skel.h
TARGET     := scx_numa

BPF_CFLAGS := -g -O2 -Wall -Wno-missing-declarations \
              -Wno-compare-distinct-pointer-types \
              -target bpf -mcpu=v3 -D__TARGET_ARCH_$(ARCH) -I$(BUILD_DIR)

USER_CFLAGS := -g -O2 -Wall -I$(BUILD_DIR) \
               $(shell pkg-config --cflags libbpf 2>/dev/null)
USER_LDLIBS := $(shell pkg-config --libs libbpf 2>/dev/null || echo -lbpf) \
               -lelf -lz -lpthread


.PHONY: all clean run check topo check-kfuncs test snapshot
.DELETE_ON_ERROR:

all: check $(TARGET)

check:
	@command -v $(BPFTOOL) >/dev/null || { echo "error: bpftool not found"; exit 1; }
	@command -v $(CLANG)   >/dev/null || { echo "error: clang not found";   exit 1; }
	@test -r /sys/kernel/btf/vmlinux || \
	  { echo "error: /sys/kernel/btf/vmlinux missing (need CONFIG_DEBUG_INFO_BTF=y)"; exit 1; }

$(BUILD_DIR):
	mkdir -p $@

$(VMLINUX_H): | $(BUILD_DIR)
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@

$(BPF_OBJ): scx_numa.bpf.c scx_numa.h $(VMLINUX_H) | $(BUILD_DIR)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

$(BPF_LINKED): $(BPF_OBJ)
	$(BPFTOOL) gen object $@ $<

$(SKEL_H): $(BPF_LINKED)
	$(BPFTOOL) gen skeleton $< name scx_numa > $@

$(TARGET): scx_numa.c topo.c topo.h locator.c locator.h policy.c policy.h pmu.c pmu.h scx_numa.h $(SKEL_H)
	$(CC) $(USER_CFLAGS) scx_numa.c topo.c locator.c policy.c pmu.c -o $@ $(USER_LDLIBS)

topo: topo_tool

topo_tool: topo.c topo_tool.c topo.h scx_numa.h
	$(CC) -g -O2 -Wall topo.c topo_tool.c -o $@

$(BUILD_DIR)/test_locator: locator.c locator.h scx_numa.h selftest/test_locator.c | $(BUILD_DIR)
	$(CC) -g -O2 -Wall -I. locator.c selftest/test_locator.c -o $@

$(BUILD_DIR)/test_policy: policy.c policy.h locator.h topo.h scx_numa.h selftest/test_policy.c | $(BUILD_DIR)
	$(CC) -g -O2 -Wall -I. policy.c selftest/test_policy.c -o $@

# No root, no BPF toolchain, no NUMA hardware needed.
test: topo_tool $(BUILD_DIR)/test_locator $(BUILD_DIR)/test_policy
	selftest/test_topo.sh
	$(BUILD_DIR)/test_locator
	$(BUILD_DIR)/test_policy

# Keep a named copy of the binary that is currently built, so later milestones can be compared
# against it. Does NOT rebuild: take the snapshot before changing the sources.
#   make snapshot TAG=m1   ->   bin/scx_numa-m1   (use with PREV_BIN in tools/run_matrix.sh)
snapshot:
	@test -n "$(TAG)" || { echo "usage: make snapshot TAG=m1"; exit 1; }
	@test -x $(TARGET) || { echo "error: $(TARGET) is not built"; exit 1; }
	@mkdir -p bin && cp $(TARGET) bin/scx_numa-$(TAG) && echo "saved bin/scx_numa-$(TAG)"

# Verifies that the kernel provides what scx_numa.bpf.c declares: kfuncs by name, and the
# sched_ext constants hardcoded as SN_* by value (when the kernel BTF contains them).
check-kfuncs: $(VMLINUX_H)
	@for f in scx_bpf_select_cpu_dfl scx_bpf_dsq_insert scx_bpf_dsq_insert_vtime \
	          scx_bpf_dsq_move_to_local scx_bpf_create_dsq scx_bpf_task_cpu \
	          scx_bpf_get_idle_cpumask scx_bpf_get_idle_smtmask scx_bpf_put_idle_cpumask \
	          scx_bpf_test_and_clear_cpu_idle bpf_cpumask_test_cpu; do \
	  if $(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux | grep -q "FUNC '"$$f"'"; \
	  then echo "ok       $$f"; else echo "MISSING  $$f"; fi; done
	@chk() { \
	  if grep -qE "$$2" $(VMLINUX_H); then echo "ok       $$1"; \
	  elif grep -q "$$1 =" $(VMLINUX_H); then echo "MISMATCH $$1 differs from SN_* in scx_numa.bpf.c"; \
	  else echo "unknown  $$1 (not in BTF, cannot verify)"; fi; }; \
	chk SCX_ENQ_LAST     'SCX_ENQ_LAST = 2199023255552(ULL)?[ ,]'; \
	chk SCX_OPS_ENQ_LAST 'SCX_OPS_ENQ_LAST = 2(ULL)?[ ,]'

run: $(TARGET)
	sudo ./$(TARGET) -a -v -i 1

clean:
	rm -rf $(BUILD_DIR) $(TARGET) topo_tool
