all := libaxil-tty
SONAME-libaxil-tty := axil-tty

# -I../axil/include, ahead of /usr/include: this module is loaded from
# ../axil/lib (see the site's LD_LIBRARY_PATH), so it must be built against the
# headers of the library it actually binds to. Without it the build resolves
# <ttypt/axil.h> from a system copy that `sudo make install` refreshes by hand,
# which silently breaks as soon as a new axil entry point is added here --
# "implicit declaration of function axil_generation". Same pattern as the
# -I../axil-tty/include in axil-nd/Makefile.

LDLIBS-libaxil-tty := -laxil -lcorm -lxylem
LDLIBS-libaxil-tty-Windows := -lstele -lws2_32
LDFLAGS-libaxil-tty-Windows := -Wl,--export-all-symbols
LDFLAGS-libaxil-tty-Darwin := -undefined dynamic_lookup

share != [ -d ./htdocs ] && find ./htdocs -type f 2>/dev/null || true
share-dir := axil

-include ttypt/include.mk

CFLAGS += -g \
	-I../axil/include \
	-DAXIL_PREFIX='"$(PREFIX)"' \
	-DAXIL_HTDOCS='"$(PREFIX)/share/axil/htdocs"'