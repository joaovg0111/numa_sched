.PHONY: all clean migr numa benchmark fetch test

all: migr numa benchmark

migr:
	$(MAKE) -C migr

numa:
	$(MAKE) -C numa

benchmark:
	$(MAKE) -C benchmark

# Unit/functional tests that need no root, no BPF toolchain and no NUMA hardware.
test:
	$(MAKE) -C numa test
	python3 -m unittest discover -s tests -v

fetch:
	$(MAKE) -C benchmark fetch

clean:
	$(MAKE) -C migr clean
	$(MAKE) -C numa clean
	$(MAKE) -C benchmark clean