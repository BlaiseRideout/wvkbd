VERSION = 0.21
# -O2: upstream builds without optimisation (-g only), which made the autocorrect scan ~3x slower
CFLAGS = -O2 -DVERSION=\"$(VERSION)\" -D_XOPEN_SOURCE=700
PREFIX = /usr/local
MANPREFIX = ${PREFIX}/share/man
LAYOUT = mobintl
