# PS5 Real-Debrid Downloader — PS5 payload (FW 14.42+) & native Linux host build / test suite.
#
#   make            build PS5 ELF payload: ps5-realdebrid-downloader.elf (requires PS5_PAYLOAD_SDK)
#   make host       build native Linux binary: build/ps5-rd-host
#   make test       run full ASan/UBSan host C unit/integration tests + Web UI validation
#   make clean      remove build artifacts

SDK         ?= $(PS5_PAYLOAD_SDK)
PS5_CC      := $(SDK)/bin/prospero-clang
PS5_CFLAGS  := -std=gnu11 -target x86_64-sie-ps5 -O2 -Wall -Wextra -Wno-unused-parameter -Wframe-larger-than=8192 -Isrc -Ibuild
PS5_INC     := -I$(SDK)/target/include
PS5_LIBS    := $(SDK)/target/lib/libcurl.a \
               $(SDK)/target/lib/libarchive.a \
               $(SDK)/target/lib/libmbedtls.a \
               $(SDK)/target/lib/libmbedx509.a \
               $(SDK)/target/lib/libmbedcrypto.a \
               $(SDK)/target/lib/liblzma.a \
               $(SDK)/target/lib/libzstd.a \
               $(SDK)/target/lib/libbz2.a \
               $(SDK)/target/lib/libz.a \
               -lSceNet -lSceSystemService -lkernel_sys -lpthread -lkernel

HOSTCC      ?= $(shell command -v clang 2>/dev/null || echo gcc)
HOSTCFLAGS  := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Isrc -Ibuild
HOSTFRAME   := -Wframe-larger-than=8192
ASANFLAGS   := -fsanitize=address,undefined
HOST_LIBS   := $(shell pkg-config --libs libcurl libarchive 2>/dev/null || echo "-lcurl -larchive") -lpthread -lm
PYTHON      ?= python3

ELF         := ps5-realdebrid-downloader.elf
HOST_BIN    := build/ps5-rd-host
WEB_HDR     := build/web_index.h

CORE_SRCS   := src/util.c src/log.c src/platform.c src/config.c src/storage.c \
               src/http_client.c src/realdebrid.c src/extractor.c src/downloader.c src/web.c
ALL_SRCS    := $(CORE_SRCS) src/main.c
HEADERS     := $(wildcard src/*.h) assets/cacert_pem.h $(WEB_HDR)

.PHONY: all ps5 host test clean

all: ps5
ps5: $(ELF)

$(WEB_HDR): web/index.html tools/embed.py
	@mkdir -p build
	$(PYTHON) tools/embed.py $< $@ g_web_index

$(ELF): $(ALL_SRCS) $(HEADERS)
	$(PS5_CC) $(PS5_CFLAGS) $(PS5_INC) -o $@ $(ALL_SRCS) $(PS5_LIBS)
	@ls -lh $@

host: $(HOST_BIN)
$(HOST_BIN): $(ALL_SRCS) $(HEADERS)
	@mkdir -p build
	$(HOSTCC) $(HOSTCFLAGS) $(HOSTFRAME) -o $@ $(ALL_SRCS) $(HOST_LIBS)

# ---- Host ASan/UBSan test suite ----
T := build/tests
TESTS := test_util test_storage test_config test_realdebrid test_extractor test_downloader test_web

$(T):
	@mkdir -p $@

$(T)/test_util: tests/test_util.c src/util.c src/util.h | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_util.c src/util.c

$(T)/test_storage: tests/test_storage.c src/storage.c src/util.c src/storage.h src/util.h | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_storage.c src/storage.c src/util.c -lpthread

$(T)/test_config: tests/test_config.c src/config.c src/log.c src/util.c src/config.h | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_config.c src/config.c src/log.c src/util.c -lpthread

$(T)/test_realdebrid: tests/test_realdebrid.c src/realdebrid.c src/http_client.c src/log.c src/util.c | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_realdebrid.c src/realdebrid.c src/http_client.c src/log.c src/util.c $(HOST_LIBS)

$(T)/test_extractor: tests/test_extractor.c src/extractor.c src/http_client.c src/storage.c src/config.c src/platform.c src/log.c src/util.c | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_extractor.c src/extractor.c src/http_client.c src/storage.c src/config.c src/platform.c src/log.c src/util.c $(HOST_LIBS)

$(T)/test_downloader: tests/test_downloader.c src/downloader.c src/extractor.c src/realdebrid.c src/http_client.c src/storage.c src/config.c src/platform.c src/log.c src/util.c | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_downloader.c src/downloader.c src/extractor.c src/realdebrid.c src/http_client.c src/storage.c src/config.c src/platform.c src/log.c src/util.c $(HOST_LIBS)

$(T)/test_web: tests/test_web.c $(CORE_SRCS) $(HEADERS) | $(T)
	$(HOSTCC) $(HOSTCFLAGS) $(ASANFLAGS) -o $@ tests/test_web.c $(CORE_SRCS) $(HOST_LIBS)

test: $(addprefix $(T)/,$(TESTS)) $(HOST_BIN)
	@set -e; for t in $(TESTS); do \
		echo "== $$t"; \
		./$(T)/$$t; \
	done
	@if command -v node >/dev/null 2>&1; then \
		echo "== test_ui.mjs"; \
		node tests/test_ui.mjs; \
	fi
	@echo "ALL TESTS PASSED"

clean:
	rm -rf build dist $(ELF) SHA256SUMS.txt
