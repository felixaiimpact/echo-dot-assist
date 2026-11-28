# hassmic Live (docs/live.md): the fork's make rules, kept out of the Makefile, which upstream changes almost every day.
# The Makefile includes this file at one line tagged live-hook (docs/live.md), after HASSMIC is defined and
# before the first rule that uses it, so that Live's sources can join HASSMIC here.  Only rules that extend another's
# prerequisites (unit) and targets of our own: nothing here may come before the Makefile's default goal.

# The link's wire format (docs/live.md "Link protocol"): the C codec and framing layer (src/hassmic/live_proto.c)
# under ASan and UBSan against tests/live_vectors, which tests/live_vectors/gen.py makes from the Python reference
# (tests/livelink.py) and checks again; its reading and sending sides on two threads under TSan; then both codecs
# on the same mutated messages, the C framing layer serving the Python client over TCP, and the reference's stand-in
# Echo against its client (tests/unit/live_proto_ref.py).
LIVE_PROTO := src/hassmic/live_proto.c src/hassmic/noise.c src/hassmic/hash.c src/third_party/monocypher.c
unit: unit-live_proto
unit-live_proto:
	@mkdir -p build
	cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/hassmic tests/unit/live_proto_test.c $(LIVE_PROTO) -o build/live_proto_test && build/live_proto_test tests/live_vectors
	cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/hassmic tests/unit/live_proto_peer.c $(LIVE_PROTO) -o build/live_proto_peer
	@# the reading side and the sending side on two threads, as live_proto.h allows, under ThreadSanitizer (without
	@# address randomization where setarch can: an older TSan cannot map its shadow beside 32 bits of it)
	cc -O1 -g -Wall -Wextra -fsanitize=thread -Isrc/hassmic tests/unit/live_proto_race.c $(LIVE_PROTO) -lpthread -o build/live_proto_race
	if setarch "$$(uname -m)" --addr-no-randomize true 2>/dev/null; then setarch "$$(uname -m)" --addr-no-randomize build/live_proto_race tests/live_vectors; else build/live_proto_race tests/live_vectors; fi
	.venv/bin/python tests/live_vectors/gen.py --check
	.venv/bin/python tests/unit/live_proto_ref.py build/live_proto_peer
.PHONY: unit-live_proto

# The link fuzzed (tests/unit/livefuzz_*.c, tests/unit/livefuzz.h): libFuzzer for FUZZ_SECS each (the Makefile's, 60
# by default), as unit-plugfuzz and like it not one of `make unit` (clang with its fuzzer and sanitizer runtimes).
#   decode  live_decode on any bytes against the specification's table, and decode -> encode -> decode
#   encode  live_encode on any message, encode -> decode -> encode
#   text    live_text_ok against the rule by code point, live_text_clean's output, cut and in place
#   nokey   live_link_input from a client without the key, in any pieces: strangers, a replayed message 1, no key, a
#           link used after live_link_wipe
#   keyed   the link after a real handshake with the specification's initiator: plaintexts, frames of no key, raw
#           bytes, replays, lost frames, changed bytes, the nonces' end, the Echo's own sealing; each frame's event
#           against the specification's model
#   wakefw  src/hassmic/wake_fw.c: the manifest's shape, the locale's choice, the scan of a generated tree
# One or some: make unit-livefuzz LIVEFUZZ="keyed nokey".  LIVEFUZZ_SAN=memory: under MSan instead (another binary
# beside the first).  LIVEFUZZ_CC: a clang whose runtimes are elsewhere ("clang -resource-dir=...").  Seeds come from
# tests/live_vectors; what a run finds stays in build/livefuzz-<name>-corpus for the next; a crash is left as
# build/livefuzz-<name>-crash-*, run again by giving it to build/livefuzz_<name>.<san> as its argument
# (LIVEFUZZ_TRACE=1: the keyed target says each step, the wakefw one keeps its tree).  Then what decode and text
# kept goes through both codecs and both text rules, C's and tests/livelink.py's (live_proto_ref.py --corpus).
LIVEFUZZ ?= decode encode text nokey keyed wakefw
LIVEFUZZ_CC ?= clang
LIVEFUZZ_SAN ?= address,undefined
LIVEFUZZ_ARGS ?=
LIVE_COMMA := ,
LIVEFUZZ_TAG = $(firstword $(subst $(LIVE_COMMA), ,$(LIVEFUZZ_SAN)))
# Monocypher is not what is fuzzed and takes most of the time: built at -O2 on its own, without the fuzzer's coverage
# and (but under MSan, which must see every write) without the sanitizers.  noise.c and hash.c are fuzzed with the link
LIVEFUZZ_MONO = build/livefuzz_monocypher.$(LIVEFUZZ_TAG).o
livefuzz_src = $(if $(filter wakefw,$(1)),src/hassmic/wake_fw.c,src/hassmic/live_proto.c src/hassmic/noise.c src/hassmic/hash.c $(LIVEFUZZ_MONO))
livefuzz_len = $(if $(filter keyed,$(1)),16384,$(if $(filter nokey,$(1)),12000,$(if $(filter wakefw,$(1)),600,4200)))
unit-livefuzz:
	@mkdir -p build
	$(LIVEFUZZ_CC) -O2 -g -c $(if $(filter memory,$(LIVEFUZZ_SAN)),-fsanitize=memory -fsanitize-memory-track-origins) src/third_party/monocypher.c -o $(LIVEFUZZ_MONO)
	set -e; $(foreach t,$(LIVEFUZZ), mkdir -p build/livefuzz-$(t)-corpus; \
	  $(LIVEFUZZ_CC) -O1 -g -Wall -Wextra -fsanitize=fuzzer,$(LIVEFUZZ_SAN) -fno-sanitize-recover=all $(if $(filter memory,$(LIVEFUZZ_SAN)),-fsanitize-memory-track-origins) \
	    -Isrc/hassmic -Isrc/include tests/unit/livefuzz_$(t).c $(call livefuzz_src,$(t)) -o build/livefuzz_$(t).$(LIVEFUZZ_TAG); \
	  LIVEFUZZ_SEEDS=build/livefuzz-$(t)-corpus build/livefuzz_$(t).$(LIVEFUZZ_TAG) -max_total_time=$(FUZZ_SECS) -max_len=$(call livefuzz_len,$(t)) \
	    -timeout=20 -print_final_stats=1 -artifact_prefix=build/livefuzz-$(t)-crash- $(LIVEFUZZ_ARGS) build/livefuzz-$(t)-corpus;)
	$(if $(filter decode text,$(LIVEFUZZ)),cc -O1 -g -Wall -Wextra -fsanitize=address$(LIVE_COMMA)undefined -fno-sanitize-recover=all -Isrc/hassmic tests/unit/live_proto_peer.c $(LIVE_PROTO) -o build/live_proto_peer && \
	  .venv/bin/python tests/unit/live_proto_ref.py build/live_proto_peer --corpus $(if $(filter decode,$(LIVEFUZZ)),build/livefuzz-decode-corpus):$(if $(filter text,$(LIVEFUZZ)),build/livefuzz-text-corpus))
.PHONY: unit-livefuzz

# The firmware's other wake word model sets (src/hassmic/wake_fw.c; docs/live.md "Firmware wake word models"), in every
# build of the daemon (the device's, the PC's, qemu's); make unit-wake_fw: the board manifests' shape, the locale for a
# language, the scan against a stand-in tree with junk in it (tests/unit/wake_fw_test.c)
HASSMIC += src/hassmic/wake_fw.c
unit: unit-wake_fw
unit-wake_fw:
	@mkdir -p build
	cc -O2 -Wall -Wextra -Isrc/hassmic -Isrc/include tests/unit/wake_fw_test.c src/hassmic/wake_fw.c -o build/wake_fw_test && build/wake_fw_test
.PHONY: unit-wake_fw

# hassmic Live on the Echo (docs/live.md "Design"): the link's server, the session, the hooks' far ends (live.c), the
# audio of a session (live_audio.c), the link's codec and framing (live_proto.c), in every build of the daemon
HASSMIC += src/hassmic/live.c src/hassmic/live_audio.c src/hassmic/live_proto.c
HASSMIC += src/hassmic/live_web.c src/hassmic/live_diag.c src/hassmic/live_diag_an.c     # (the page and the audio test: below)

# Live's audio alone (src/hassmic/live_audio.c): the ring, one signal from the backlog to the session's end at one gain
# and every sample in its place, the bounds, the suppressor, the ducking (tests/unit/live_test.c), under ASan and UBSan
unit: unit-live
unit-live:
	@mkdir -p build
	cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/hassmic tests/unit/live_test.c src/hassmic/live_audio.c src/hassmic/micgain.c -lm -o build/live_test && build/live_test
.PHONY: unit-live

# The PC's daemon under ThreadSanitizer, and under ASan + UBSan, for tests/fake_live_stress.py (--build tsan|asan):
# Live's threads (the link's, the capture's, call.c's playout, the core's) against each other over hundreds of sessions
LIVE_HOST_SRC = $(HASSMIC) $(BOARD) src/hassmic/audio_file.c src/hassmic/wake_none.c src/hassmic/sound_none.c src/hassmic/whisper_none.c
build/hassmic-host-tsan: $(LIVE_HOST_SRC) $(HASSMIC_H) build/.device build/libmbedtls-host.a
	@mkdir -p build
	cc -O1 -g -fsanitize=thread -Wall -Wextra $(DEFS) -Isrc/include -Isdk -Isrc/hassmic $(MBEDTLS_INC) $(filter %.c,$^) -o $@ build/libmbedtls-host.a -lpthread -lm -ldl -lopus -lz
build/hassmic-host-asan: $(LIVE_HOST_SRC) $(HASSMIC_H) build/.device build/libmbedtls-host.a
	@mkdir -p build
	cc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra $(DEFS) -Isrc/include -Isdk -Isrc/hassmic $(MBEDTLS_INC) $(filter %.c,$^) -o $@ build/libmbedtls-host.a -lpthread -lm -ldl -lopus -lz

# Live's port in root's firewall (scripts/device/lockdown.sh LIVE_JUMP): third in INPUT, to hassmic_in (the local
# network only), both ways of loading, the check, a SYN walked through the chain (tests/unit/live_lockdown_test.py)
unit: unit-live_lockdown
unit-live_lockdown:
	.venv/bin/python tests/unit/live_lockdown_test.py
.PHONY: unit-live_lockdown

# Live on the settings page and its audio test (docs/live.md "The settings page's API"): the API (live_web.c, reached from web.c at one
# line), the test's runner (live_diag.c) and its measurement (live_diag_an.c), in every build of the daemon; the page's
# own file (web/live.js: the Live page, registered with app.js's tables when it loads) among the page's assets
# (added to HASSMIC above, beside live.c: the sanitizers' builds take their sources where their rules are read, and
# after this line was too late for them: build/hassmic-host-tsan did not link from the page's merge on)
WEB += web/live.js:/live.js

# The audio test's measurement alone (live_diag_an.c): the sound, echoes of known delay and level over rooms of known
# noise, lost blocks, bursts put back on their clock, digital silence, Live's own chain, the verdicts and the
# recommendation (tests/unit/live_diag_test.c), under ASan and UBSan
unit: unit-live_diag
unit-live_diag:
	@mkdir -p build
	cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/hassmic tests/unit/live_diag_test.c src/hassmic/live_diag_an.c src/hassmic/live_audio.c src/hassmic/micgain.c -lm -o build/live_diag_test && build/live_diag_test
.PHONY: unit-live_diag

# The Live page's words (web/live.js hmlive, pure): END reasons, the wake word's slot, the bridge's line, the card's
# warnings, the audio test's table and recommendation, through node (tests/unit/web_live_test.py)
unit: unit-web_live
unit-web_live:
	if command -v node >/dev/null; then .venv/bin/python tests/unit/web_live_test.py; else echo "web live: node missing, skipped"; fi
.PHONY: unit-web_live
