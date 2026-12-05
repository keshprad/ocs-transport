.PHONY: all check check-service mscclpp clean

all:
	$(MAKE) -C service all build/test_inc
	$(MAKE) -C application all

check check-service:
	$(MAKE) -C service $@

mscclpp:
	$(MAKE) -C application $@

clean:
	$(MAKE) -C service clean
	$(MAKE) -C application clean
