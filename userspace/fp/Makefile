CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc

TBASE_DIR := ../tbase
DRV_FP_DIR := ../../drivers/fingerprint

CFLAGS := -O2 -g -Wall -Wextra \
	-I$(TBASE_DIR)/MobiCoreDriverLib/ClientLib/public \
	-I$(TBASE_DIR)/common/MobiCore/inc \
	-I$(DRV_FP_DIR)

LDFLAGS := -L$(TBASE_DIR)/build -Wl,-rpath,/usr/local/lib -lMcClient -lpthread

all: g9209-fp-cli

g9209-fp-cli: g9209-fp-cli.o bauth_client.o
	$(CC) $^ -o $@ $(LDFLAGS)

%.o: %.c bauth_client.h $(DRV_FP_DIR)/vfs7xxx_uapi.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o g9209-fp-cli
