.PHONY: all clean migr numa benchmark fetch test

all: migr numa benchmark

migr:
	$(MAKE) -C schedulers/migr

numa:
	$(MAKE) -C schedulers/numa

benchmark:
	$(MAKE) -C benchmark

# Unit/functional tests that need no root, no BPF toolchain and no NUMA hardware.
test:
	$(MAKE) -C schedulers/numa test
	python3 -m unittest discover -s tools/selftest -v
	bash tools/selftest/test_run_matrix.sh

fetch:
	$(MAKE) -C benchmark fetch

clean:
	$(MAKE) -C schedulers/migr clean
	$(MAKE) -C schedulers/numa clean
	$(MAKE) -C benchmark clean