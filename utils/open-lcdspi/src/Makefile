override CFLAGS += -Wall -Wextra
LIBS := -lubus -lubox -luci -lblobmsg_json

all: open-lcdspi

open-lcdspi: open-lcdspi.c font8x8.h font_zh16.h
	$(CC) $(CFLAGS) -o $@ open-lcdspi.c $(LDFLAGS) $(LIBS)

clean:
	rm -f open-lcdspi
