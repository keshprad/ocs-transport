.PHONY: all check check-service check-mscclpp mscclpp bench clean

all:
	$(MAKE) -C service all build/test_inc
	$(MAKE) -C application all

check check-service:
	$(MAKE) -C service $@

mscclpp check-mscclpp bench:
	$(MAKE) -C application $@

clean:
	$(MAKE) -C service clean
	$(MAKE) -C application clean
