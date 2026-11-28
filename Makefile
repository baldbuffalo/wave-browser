# Root entry point for the Wii U build.
# Keep all Wii U source selection and toolchain configuration in WiiU/Makefile.

.DEFAULT_GOAL := all

.PHONY: all clean release

all:
	$(MAKE) -C WiiU all

clean:
	$(MAKE) -C WiiU clean

release:
	$(MAKE) -C WiiU release
