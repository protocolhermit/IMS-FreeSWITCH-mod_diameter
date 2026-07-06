PKG_CONFIG_PATH := /usr/local/freeswitch/lib/pkgconfig
PKGCONF := PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config
FS_CFLAGS := $(shell $(PKGCONF) --cflags freeswitch)
MODDIR := $(shell $(PKGCONF) --variable=modulesdir freeswitch)
CFLAGS += -fPIC -g -O2 -Wall $(FS_CFLAGS)
LDLIBS := -lfdcore -lfdproto -lpthread
SRCS := $(wildcard src/*.c)
HDRS := $(wildcard src/*.h)

mod_diameter.so: $(SRCS) $(HDRS)
	$(CC) -shared $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

install: mod_diameter.so
	sudo cp mod_diameter.so $(MODDIR)/

clean:
	rm -f mod_diameter.so

.PHONY: install clean
