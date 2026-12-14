# SPDX-License-Identifier: GPL-2.0-only
#
# Static checks and the optional self-hosted build/load path used by CI.

SHELL := /bin/bash
PYTHON ?= python3
SHELLCHECK ?= shellcheck
SHELLCHECK_OPTS ?= --severity=warning
SCX_ROOT ?= $(HOME)/workspace/scx
SCX_SUB ?= $(SCX_ROOT)/scheds/rust/scx_fcp
BUILD_DIR ?= build

TRACKED_SH := $(shell git ls-files '*.sh' '.githooks/commit-msg')
TRACKED_PY := $(shell git ls-files '*.py')

.PHONY: all check check-shell check-python check-links check-public \
	install-hooks build smoke clean

all: build

check: check-shell check-python check-links check-public

check-shell:
	@if command -v $(SHELLCHECK) >/dev/null 2>&1; then \
		$(SHELLCHECK) $(SHELLCHECK_OPTS) $(TRACKED_SH); \
	else \
		echo "shellcheck not installed; skipping shell lint"; \
	fi
	@bash -n $(TRACKED_SH)

check-python:
	@$(PYTHON) -m py_compile $(TRACKED_PY)

check-links:
	@$(PYTHON) tests/check-links.py

check-public:
	@$(PYTHON) tests/check-public.py

install-hooks:
	git config core.hooksPath .githooks
	chmod +x .githooks/commit-msg
	@echo "installed .githooks/commit-msg"

build:
	@SCX_ROOT="$(SCX_ROOT)" SCX_SUB="$(SCX_SUB)" BUILD_DIR="$(BUILD_DIR)" \
		./scripts/ci_build.sh

smoke: build
	@sudo ./tests/smoke.sh

clean:
	rm -f $(BUILD_DIR)/scx_fcp
