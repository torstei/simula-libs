# Builds the simwin modules into build/; programs then compile with
#   cim -L<simwin>/build prog.sim

CIM ?= cim
BUILD = build
CIMLIB = $(dir $(shell command -v $(CIM)))../lib
LDFLAGS = -Wl,-rpath,$(CIMLIB)
SDLCFLAGS = $(shell pkg-config --cflags sdl3 pangocairo)
LIBS = $(shell pkg-config --libs sdl3 pangocairo) -lm

MODULES = settools utilities windowtools
COBJECTS = util core
TESTS = settools_test utilities_test windowtools_test items_test

all: $(MODULES:%=$(BUILD)/%.atr) $(COBJECTS:%=$(BUILD)/%.o)

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) -O2 -Wall -c $< -o $@ $(SDLCFLAGS)

$(BUILD)/windowtools.atr: $(BUILD)/settools.atr $(BUILD)/utilities.atr

$(BUILD)/%.atr: %.sim | $(BUILD)
	cp $< $(BUILD)/
	cd $(BUILD) && $(CIM) -c $<

$(BUILD):
	mkdir -p $@

check: all
	@cd tests && for t in $(TESTS); do \
	  $(CIM) -L../$(BUILD) --ldflags="$(LDFLAGS) $(COBJECTS:%=../$(BUILD)/%.o) $(LIBS)" $$t.sim > $$t.log 2>&1 || { cat $$t.log; exit 1; }; \
	  if [ -f $$t.input ]; then ./$$t a1 "" a3 < $$t.input > $$t.out; \
	  elif [ -f $$t.script ]; then SDL_VIDEO_DRIVER=offscreen SIMWIN_SCRIPT=$$t.script timeout 60 ./$$t > $$t.out; \
	  else ./$$t a1 "" a3 > $$t.out; fi \
	    && diff -u $$t.expected $$t.out && echo "PASS: $$t" || exit 1; \
	done

clean:
	rm -rf $(BUILD)
	cd tests && rm -f $(TESTS) *.c *.o *.shl *.log *.out *.tmp

.PHONY: all check clean
