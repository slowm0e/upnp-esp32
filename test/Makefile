# make -C test                     builds the speaker for this computer and runs every test (3 min)
# make -C test e2e ONLY=pause_resume    one scenario
# make -C test e2e SAN=thread           looks for races
# Needs gcc, ffmpeg, python3 with numpy, and node 22 for the Wi-Fi setup test.
CORE := $(wildcard ../components/core/*.c)
CFLAGS := -std=gnu11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -I../components/core/include -I../components/minimp3
SAN ?= address,undefined
comma := ,
B := build-$(firstword $(subst $(comma), ,$(SAN)))

all: unit improv e2e

$(B)/page.c: ../components/core/settings.html ../components/core/embed.py
	@mkdir -p $(B)
	python3 ../components/core/embed.py $< $@

$(B)/speaker: host/harness.c $(CORE) $(B)/page.c $(wildcard ../components/core/include/*.h ../components/core/*.h)
	$(CC) $(CFLAGS) -fsanitize=$(SAN) -o $@ host/harness.c $(CORE) $(B)/page.c -lm -lpthread

# The unit tests link the harness as a library, without its main().
$(B)/unit: host/unit.c host/harness.c $(CORE) $(B)/page.c
	$(CC) $(CFLAGS) -fsanitize=$(SAN) -Dmain=harness_main -c -o $(B)/harness_lib.o host/harness.c
	$(CC) $(CFLAGS) -fsanitize=$(SAN) -o $@ host/unit.c $(B)/harness_lib.o $(CORE) $(B)/page.c -lm -lpthread

unit: $(B)/unit
	$(B)/unit

e2e: $(B)/speaker
	python3 e2e.py $(B)/speaker $(ONLY)

improv: host/improv_stdio.c ../components/core/improv.c
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -fsanitize=$(SAN) -o $(B)/improv_stdio $^
	npm install --no-save --silent improv-wifi-serial-sdk@2.10.0
	node improv.test.mjs $(B)/improv_stdio

clean:
	rm -rf build-*
.PHONY: all unit improv e2e clean
