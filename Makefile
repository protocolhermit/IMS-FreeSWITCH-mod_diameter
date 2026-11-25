PKG_CONFIG_PATH := /usr/local/freeswitch/lib/pkgconfig
PKGCONF := PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config
FS_CFLAGS := $(shell $(PKGCONF) --cflags freeswitch)
MODDIR := $(shell $(PKGCONF) --variable=modulesdir freeswitch)
CFLAGS += -fPIC -g -O2 -Wall $(FS_CFLAGS)
LDLIBS := -lfdcore -lfdproto -lpthread
LIBTOOL := libtool --quiet --tag=CC
SRCS := $(wildcard src/*.c)
HDRS := $(wildcard src/*.h)
OBJS := $(SRCS:.c=.lo)

mod_diameter.la: $(OBJS)
	$(LIBTOOL) --mode=link $(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS) -rpath $(MODDIR) -module -avoid-version -shared

src/%.lo: src/%.c $(HDRS)
	$(LIBTOOL) --mode=compile $(CC) $(CFLAGS) -c $< -o $@

install: mod_diameter.la
	$(LIBTOOL) --mode=install install -c mod_diameter.la $(MODDIR)/

clean:
	$(LIBTOOL) --mode=clean rm -f mod_diameter.la $(OBJS)

test:
	$(CC) -Wall -Wextra -o tests/test_num tests/test_num.c && tests/test_num

.PHONY: install clean test
