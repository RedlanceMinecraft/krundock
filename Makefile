CC ?= cc
LIBKRUN_LIB ?= /opt/homebrew/opt/libkrun/lib
LIBKRUN_INC ?= /opt/homebrew/opt/libkrun/include
CFLAGS := -std=c11 -O3 -Wall -Wextra -Werror -pthread -D_DARWIN_C_SOURCE -I$(LIBKRUN_INC)
LDFLAGS := -pthread -L$(LIBKRUN_LIB) -lkrun \
           -Wl,-rpath,@executable_path/../lib \
           -Wl,-rpath,/opt/homebrew/opt/libkrun/lib \
           -Wl,-rpath,/opt/homebrew/lib

.PHONY: all clean

all: krundock

krundock: host/krundock.c host/krundock.entitlements
	$(CC) $(CFLAGS) host/krundock.c -o krundock $(LDFLAGS)
	codesign --entitlements host/krundock.entitlements --force -s - krundock
	@ls -lh krundock

clean:
	rm -f krundock
