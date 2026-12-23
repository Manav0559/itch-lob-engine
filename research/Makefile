# One command regenerates every table and figure in research/results/:
#
#   make -C research            (= make -C research research)
#
# Steps: fetch + checksum-verify the public NASDAQ sample day (skipped if
# already present), build the C++ exporter, export top-5 book snapshots for
# the pre-registered symbols in config.json, run the analysis.
# Needs: cmake, a C++20 compiler, zlib, uv (https://docs.astral.sh/uv/).

DAY      := $(shell python3 -c "import json;print(json.load(open('config.json'))['day'])")
SYMBOLS  := $(shell python3 -c "import json;print(' '.join(json.load(open('config.json'))['symbols']))")
BUILD    := ../build
RAW      := data/$(DAY).NASDAQ_ITCH50.gz
EXPORT   := data/export_$(DAY)

.PHONY: research all data build export analyze test clean-export

research all: export analyze

data:
	./fetch_data.sh $(DAY)

build:
	cmake -S .. -B $(BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD) --target ofi_export --parallel

$(EXPORT)/manifest.json: $(RAW) config.json | build
	mkdir -p $(EXPORT)
	$(BUILD)/ofi_export $(RAW) $(EXPORT) $(SYMBOLS)

$(RAW):
	./fetch_data.sh $(DAY)

export: build $(EXPORT)/manifest.json

analyze:
	uv run --frozen python -m ofi.run $(EXPORT) results config.json

test:
	uv run --frozen pytest -q

clean-export:
	rm -rf $(EXPORT)
