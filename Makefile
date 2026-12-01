.PHONY: all clean migr numa benchmark fetch

all: migr numa benchmark

migr:
	$(MAKE) -C migr

numa:
	$(MAKE) -C numa

benchmark:
	$(MAKE) -C benchmark

fetch:
	$(MAKE) -C benchmark fetch

clean:
	$(MAKE) -C migr clean
	$(MAKE) -C numa clean
	$(MAKE) -C benchmark clean