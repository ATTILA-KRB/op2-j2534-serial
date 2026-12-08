CC_WIN  ?= i686-w64-mingw32-gcc
WINFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu99 -static -static-libgcc -D_WIN32_WINNT=0x0601 -Wl,--no-insert-timestamp
OUT      = build

all: $(OUT)/op2serial32.dll $(OUT)/j2534test.exe test

$(OUT):
	mkdir -p $(OUT)

# __stdcall exports with undecorated names (PassThruOpen, not _PassThruOpen@8)
$(OUT)/op2serial32.dll: src/op2serial.c src/op2proto.c src/op2proto.h src/j2534.h src/op2serial32.def | $(OUT)
	$(CC_WIN) $(WINFLAGS) -shared -o $@ src/op2serial.c src/op2proto.c src/op2serial32.def \
	  -Wl,--kill-at -Wl,--enable-stdcall-fixup -lsetupapi

$(OUT)/j2534test.exe: tools/j2534test.c src/j2534.h | $(OUT)
	$(CC_WIN) $(WINFLAGS) -o $@ tools/j2534test.c

test:
	cc -std=c99 -Wall -Wextra -O1 -fsanitize=address,undefined -o $(OUT)/test_proto tests/test_proto.c src/op2proto.c
	./$(OUT)/test_proto

dist: all
	rm -rf $(OUT)/dist && mkdir -p $(OUT)/dist
	cp $(OUT)/op2serial32.dll $(OUT)/j2534test.exe install/install.cmd install/uninstall.cmd install/op2serial32.reg README.md LICENSE NOTICE $(OUT)/dist/
	cd $(OUT)/dist && shasum -a 256 op2serial32.dll j2534test.exe > SHA256SUMS.txt
	cd $(OUT) && rm -f op2serial32-dist.zip && cd dist && zip -q ../op2serial32-dist.zip *

clean:
	rm -rf $(OUT)

.PHONY: all test dist clean
