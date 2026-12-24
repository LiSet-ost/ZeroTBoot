CC      ?= gcc
CFLAGS  ?= -std=c99 -Wall -Wextra -Werror -O2
INC     := -Icore -Iports/pc_sim

CORE_SRCS := \
	core/ztb_boot.c \
	core/ztb_upgrade.c \
	core/ztb_crc32.c \
	core/ztb_sha256.c \
	core/ztb_diff.c \
	core/ztb_plat_defaults.c

SIM_SRCS := \
	ports/pc_sim/ztb_flash_port.c \
	examples/pc_sim_test.c

TARGET := ztb_pc_sim_test

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(CORE_SRCS) $(SIM_SRCS)
	$(CC) $(CFLAGS) $(INC) -o $@ $(CORE_SRCS) $(SIM_SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET) $(TARGET).exe
