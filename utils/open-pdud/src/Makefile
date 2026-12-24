override CFLAGS += -Wall -Wextra -I$(STAGING_DIR)/usr/include/modbus
LIBS := -lmodbus -lubus -lubox -luci -lblobmsg_json -lpthread

all: open-pdud

open-pdud: open-pdud.c ext-modbus.c open-pdud.h
	$(CC) $(CFLAGS) -o $@ open-pdud.c ext-modbus.c $(LDFLAGS) $(LIBS)

clean:
	rm -f open-pdud
