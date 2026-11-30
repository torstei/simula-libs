# Builds the libraries into build/, with cim, or with simc when SIMC names
# it (make SIMC=simc).  Programs then compile with
#   cim -L<simula-libs>/build prog.sim       or
#   simc -I <simula-libs>/build prog.sim
# linking the C objects and system libraries of the libraries they use (see
# the check target).

CIM ?= cim
SIMC ?=
BUILD = build

ifeq ($(SIMC),)
# cim: modules get .atr files; C code calling back into Simula uses the
# cim-callback.h installed with cim.
IFACE = atr
COMPILE_MODULE = $(CIM) -c
CIMLIB = $(dir $(shell command -v $(CIM)))../lib
RPATH = -Wl,-rpath,$(CIMLIB)
CALLBACK_CFLAGS =
compile_test = $(CIM) -L$(abspath $(BUILD)) --ldflags="$(RPATH) $(2) -lm" $(1).sim
else
# simc: modules get .simi files; C code calling back into Simula uses the
# cim-callback.h simc writes.
IFACE = simi
COMPILE_MODULE = $(SIMC) -c
CALLBACK_CFLAGS = -I$(abspath $(BUILD))/include
compile_test = $(SIMC) -I $(abspath $(BUILD)) $(1).sim $(2) -o $(1)
endif

# windowtools needs SDL3, cairo and Pango, and is built only where
# pkg-config finds them.
HAVE_WINDOWS := $(shell pkg-config --exists sdl3 pangocairo && echo yes)
WINDOW_CFLAGS = $(shell pkg-config --cflags sdl3 pangocairo)
WINDOW_LIBS = $(shell pkg-config --libs sdl3 pangocairo)

LIBRARIES = settools utilities $(if $(HAVE_WINDOWS),windowtools)

vpath %.sim $(LIBRARIES)
vpath %.c $(LIBRARIES)

# Per library: what it is built from, and what a program using it links.
settools_ATR = $(BUILD)/settools.$(IFACE)
settools_LINK =
utilities_ATR = $(BUILD)/utilities.$(IFACE)
utilities_OBJ = $(BUILD)/util.o
utilities_LINK = $(abspath $(BUILD)/util.o)
windowtools_ATR = $(BUILD)/windowtools.$(IFACE)
windowtools_OBJ = $(BUILD)/core.o
windowtools_LINK = $(abspath $(BUILD)/core.o $(BUILD)/util.o) $(WINDOW_LIBS)

settools_TESTS = settools_test
utilities_TESTS = utilities_test
windowtools_TESTS = windowtools_test items_test

all: $(foreach l,$(LIBRARIES),$($(l)_ATR) $($(l)_OBJ))

$(BUILD)/windowtools.$(IFACE): $(BUILD)/settools.$(IFACE) $(BUILD)/utilities.$(IFACE)

$(BUILD)/core.o: CFLAGS_EXTRA = $(CALLBACK_CFLAGS) $(WINDOW_CFLAGS)
ifneq ($(SIMC),)
$(BUILD)/core.o: $(BUILD)/include/cim-callback.h
$(BUILD)/include/cim-callback.h: | $(BUILD)
	$(SIMC) --write-headers $(BUILD)/include
endif

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) -O2 -Wall -c $< -o $@ $(CFLAGS_EXTRA)

$(BUILD)/%.$(IFACE): %.sim | $(BUILD)
	cp $< $(BUILD)/
	cd $(BUILD) && $(COMPILE_MODULE) $(notdir $<)

$(BUILD):
	mkdir -p $@

# Each test program reads NAME.input if there is one, or runs NAME.script
# against an offscreen display, and must print NAME.expected.
check: all
	@for l in $(LIBRARIES); do \
	  case $$l in \
	    settools) tests="$(settools_TESTS)"; link="$(settools_LINK)";; \
	    utilities) tests="$(utilities_TESTS)"; link="$(utilities_LINK)";; \
	    windowtools) tests="$(windowtools_TESTS)"; link="$(windowtools_LINK)";; \
	  esac; \
	  for t in $$tests; do \
	    ( cd $$l/tests && \
	      $(call compile_test,$$t,$$link) > $$t.log 2>&1 || { cat $$t.log; exit 1; }; \
	      if [ -f $$t.input ]; then ./$$t a1 "" a3 < $$t.input > $$t.out; \
	      elif [ -f $$t.script ]; then SDL_VIDEO_DRIVER=offscreen SIMWIN_SCRIPT=$$t.script timeout 60 ./$$t > $$t.out; \
	      else ./$$t a1 "" a3 > $$t.out; fi && \
	      diff -u $$t.expected $$t.out ) && echo "PASS: $$t" || exit 1; \
	  done; \
	done

clean:
	rm -rf $(BUILD)
	for l in settools utilities windowtools; do \
	  (cd $$l/tests && rm -f *_test *.c *.o *.shl *.log *.out *.tmp); \
	done

.PHONY: all check clean
