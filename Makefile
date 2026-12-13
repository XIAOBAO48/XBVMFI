# libpvm 宿主侧构建（macOS / Linux）。iOS 静态库请用 scripts/build-libpvm.sh
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c99
INC      = -Iinclude -Isrc
SRC      = src/rv64.c src/machine.c src/pvm_api.c
OBJ      = $(SRC:.c=.o)

all: pvm-cli

pvm-cli: $(OBJ) cli/main.c cli/debug.c
	$(CC) $(CFLAGS) $(INC) -o $@ cli/main.c cli/debug.c $(OBJ) -lm

libpvm.a: $(OBJ)
	ar rcs $@ $(OBJ)

%.o: %.c
	$(CC) $(CFLAGS) $(INC) -c -o $@ $<

# 冒烟测试：需要 ../kernel-riscv64.bin 与 ../disk.img
check: pvm-cli
	@echo "=== 冒烟测试：期望输出 '~ #' ==="
	@printf 'echo PVM_SMOKE_OK\n' | PVM_HANG=30 ./pvm-cli \
	    -kernel ../kernel-riscv64.bin -disk ../disk.img \
	    -append "root=/dev/vda rw console=hvc0 init=/init" | tail -5

clean:
	rm -f $(OBJ) pvm-cli libpvm.a