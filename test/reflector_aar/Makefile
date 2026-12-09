# test/reflector_aar -- Reflector's AAR render probe (README.md).
#
#   make -C test/reflector_aar test    the probe's host test: its portable
#                                      parts and its built-in data against
#                                      the scene, the reference and
#                                      Reference/Digests.txt (host cc)
#
# The probe itself runs on the Amiga; ReflectorAARProbe/ReadMe.txt says how.

.PHONY: test clean

test:
	$(MAKE) -C ReflectorAARProbe/Source test

clean:
	$(MAKE) -C ReflectorAARProbe/Source clean
