.PHONY: build test demo bench freeze asan
PRESET ?= release
build:
	cmake --preset $(PRESET) >/dev/null
	cmake --build --preset $(PRESET)
test: build
	@trap 'infra/pg.sh stop build/$(PRESET)/pg' EXIT; ctest --preset $(PRESET)
asan:
	$(MAKE) test PRESET=asan
demo: build
	bench/run.sh demo
bench: build
	bench/run.sh bench
freeze: build
	bench/run.sh freeze
