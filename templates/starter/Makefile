# WuBuHIVE starter. Override HIVE if this template is copied outside the repo.
HIVE ?= ../..
CC   ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -g
INC  := -I$(HIVE)/include
SRC  := $(HIVE)/src/wb_hive.c $(HIVE)/src/wb_frame.c

starter: main.c $(SRC) $(HIVE)/include/wb_hive.h $(HIVE)/include/wb_frame.h
	$(CC) $(CFLAGS) $(INC) -o $@ main.c $(SRC)

run: starter
	./starter

clean:
	rm -f starter

.PHONY: run clean
