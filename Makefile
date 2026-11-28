# Builds the simwin modules into build/; programs then compile with
#   cim -L<simwin>/build prog.sim

CIM ?= cim
BUILD = build
CIMLIB = $(dir $(shell command -v $(CIM)))../lib
LDFLAGS = -Wl,-rpath,$(CIMLIB)

MODULES = settools
TESTS = settools_test

all: $(MODULES:%=$(BUILD)/%.atr)

$(BUILD)/%.atr: %.sim | $(BUILD)
	cp $< $(BUILD)/
	cd $(BUILD) && $(CIM) -c $<

$(BUILD):
	mkdir -p $@

check: all
	@cd tests && for t in $(TESTS); do \
	  $(CIM) -L../$(BUILD) --ldflags="$(LDFLAGS)" $$t.sim > $$t.log 2>&1 || { cat $$t.log; exit 1; }; \
	  ./$$t > $$t.out && diff -u $$t.expected $$t.out && echo "PASS: $$t" || exit 1; \
	done

clean:
	rm -rf $(BUILD)
	cd tests && rm -f $(TESTS) *.c *.o *.shl *.log *.out

.PHONY: all check clean
