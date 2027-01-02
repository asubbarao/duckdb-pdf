PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=pdf
EXT_CONFIG=${PROJ_DIR}extension_config.cmake
PDF_DUCKDB_VERSION := v2.0.0
DUCKDB_GIT_VERSION ?= $(PDF_DUCKDB_VERSION)
OVERRIDE_GIT_DESCRIBE ?= $(PDF_DUCKDB_VERSION)

# Staging archives can report an alpha version even for the release commit.
# Build the pinned stable host so extension repository paths and ABI agree.
DUCKDB_PREBUILT_LIBRARY :=
DUCKDB_PREBUILT_EXTENSIONS :=
EXT_FLAGS += -DPREBUILT_BINARY= -DPREBUILT_EXTENSIONS=

# The URL tests need httpfs, which is not linked into the test binary; the
# sqllogictest runner only loads it when autoloading is allowed. Without this
# they are skipped at `require httpfs` and never run at all.
export DUCKDB_TEST_AUTOLOADING=all

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# `make test` runs DuckDB's scripts/ci/run_tests.py. By default it reports a file
# skipped at `require pdf` as a pass, so a build whose test binary cannot load
# the extension goes green having run nothing (every CI job did, from the move to
# DuckDB 2.0 until this was added). --fail-require-skip fails the batch instead.
# Skips at `require-env` (opt-in network and LibreOffice tests) still pass.
ifneq ($(TEST_RUNNER),)
TEST_RUNNER += --fail-require-skip
endif

# The Code Quality job formats with clang-format 11.0.1 and black 24 (extension-ci-tools
# _extension_code_quality.yml). Any other clang-format wraps differently, and a machine with
# none cannot run `make format-check` at all, so these run format.py with CI's exact tools.
FORMAT_WITH_CI_TOOLS = uv run --no-project --with 'clang_format==11.0.1' --with 'black==24.*' \
	--with cmake-format --with cxxheaderparser --with pcpp python3 duckdb/scripts/format.py --all

format-ci:
	$(FORMAT_WITH_CI_TOOLS) --fix --noconfirm --directories src test

format-ci-check:
	$(FORMAT_WITH_CI_TOOLS) --check --directories src test

.PHONY: format-ci format-ci-check

# The network tests need httpfs, which this tree does not build. In DuckDB 2.0
# the runner gives every test file a fresh HOME and autoinstalls from the build's
# own repository (build/<type>/repository/<version>/<platform>), so an httpfs
# installed into ~/.duckdb is never seen. Install the published one straight into
# that repository instead. Only when the network tests are on, and only where the
# tests actually run (not the outside-docker pass on Linux, which skips them).
ifneq ($(PDF_NETWORK_TESTS),)
ifneq ($(SKIP_TESTS),1)
test_release: httpfs_into_repository_release
test_debug: httpfs_into_repository_debug
test_reldebug: httpfs_into_repository_reldebug
endif
endif

INSTALL_HTTPFS_INTO_REPOSITORY = ./build/$(1)/duckdb -no-agent -c \
	"SET extension_directory = '$(PROJ_DIR)build/$(1)/repository'; INSTALL httpfs; INSTALL quack;"

httpfs_into_repository_release:
	$(call INSTALL_HTTPFS_INTO_REPOSITORY,release)
httpfs_into_repository_debug:
	$(call INSTALL_HTTPFS_INTO_REPOSITORY,debug)
httpfs_into_repository_reldebug:
	$(call INSTALL_HTTPFS_INTO_REPOSITORY,reldebug)

.PHONY: httpfs_into_repository_release httpfs_into_repository_debug httpfs_into_repository_reldebug

# The sqllogictest runner has no macOS requirement, so the Apple Vision OCR tests
# (test/sql/pdf_ocr_vision.test) are gated on this variable instead.
ifeq ($(shell uname -s),Darwin)
export PDF_VISION_TESTS = 1
# image_document needs macOS 26.
ifeq ($(shell [ "$$(sw_vers -productVersion | cut -d. -f1)" -ge 26 ] && echo yes),yes)
export PDF_VISION_DOCUMENT_TESTS = 1
endif
endif

# What `make test` must be testing: the version of the artifact just built.
# Compared against the loaded extension by test/sql/zz_build_guard.test, so a
# test binary that loads some other copy of the extension fails loudly instead
# of silently testing yesterday's build.
PDF_BUILT_VERSION = $(shell ./build/release/duckdb -unsigned -no-agent -noheader -list -c \
	"LOAD '$(PROJ_DIR)build/release/extension/$(EXT_NAME)/$(EXT_NAME).duckdb_extension'; \
	 SELECT extension_version FROM duckdb_extensions() WHERE extension_name='$(EXT_NAME)';" 2>/dev/null | tail -1)
export EXPECTED_EXT_VERSION = $(PDF_BUILT_VERSION)

# The guard asserts the pinned DuckDB (source d54cbbe3df). Community
# extension CI parses this same Makefile for `make test_release` — the
# --fail-require-skip flag and the office-conversion prerequisites in its test
# run come from here — but it builds against its own DuckDB (today v2.0.1), so
# an unconditional export would run the guard there and fail (community job
# 138968520845). Keep the workflow inputs aligned with this one Makefile pin;
# when the repo workflow is present, any mismatch stops Make before tests run.
PDF_DUCKDB_WORKFLOW := $(wildcard $(PROJ_DIR).github/workflows/MainDistributionPipeline.yml)
ifneq ($(GITHUB_REPOSITORY),duckdb/community-extensions)
ifneq ($(PDF_DUCKDB_WORKFLOW),)
PDF_WORKFLOW_DUCKDB_VERSIONS := $(shell awk '/^[[:space:]]*duckdb_version:/ { print $$2 }' $(PDF_DUCKDB_WORKFLOW) | sort -u)
ifneq ($(strip $(PDF_WORKFLOW_DUCKDB_VERSIONS)),$(PDF_DUCKDB_VERSION))
$(error repo workflow DuckDB pin '$(PDF_WORKFLOW_DUCKDB_VERSIONS)' does not match Makefile pin '$(PDF_DUCKDB_VERSION)')
endif
endif
endif

export PDF_DUCKDB_VERSION
ifeq ($(DUCKDB_VERSION),)
export PDF_LOCAL_BUILD_GUARD = 1
else ifeq ($(DUCKDB_VERSION),$(PDF_DUCKDB_VERSION))
export PDF_LOCAL_BUILD_GUARD = 1
endif

# Exercise format routing and backend failure behavior even without desktop apps.
# Compile with the extension, while CI's compiler/container is still active.
# The outside-container Linux pass deliberately skips all executable tests.
ifneq ($(SKIP_TESTS),1)
define OFFICE_CONVERSION_TEST
test_$(1): office_conversion_test_$(1) barcode_content_test_$(1) chat_reply_test_$(1) process_env_test_$(1) output_permissions_test_$(1) redact_contents_test_$(1) $(if $(filter Darwin,$(shell uname -s)),vision_helper_test_$(1))
office_conversion_test_$(1):
	./build/$(1)/extension/pdf/pdf_office_conversion_test
barcode_content_test_$(1):
	./build/$(1)/extension/pdf/pdf_barcode_content_test
chat_reply_test_$(1):
	./build/$(1)/extension/pdf/pdf_chat_reply_test
process_env_test_$(1):
	./build/$(1)/extension/pdf/pdf_process_env_test
output_permissions_test_$(1):
	./build/$(1)/extension/pdf/pdf_output_permissions_test
redact_contents_test_$(1):
	./build/$(1)/extension/pdf/pdf_redact_contents_test
vision_helper_test_$(1):
	./build/$(1)/extension/pdf/pdf_vision_helper_test
.PHONY: office_conversion_test_$(1) barcode_content_test_$(1) chat_reply_test_$(1) process_env_test_$(1) output_permissions_test_$(1) redact_contents_test_$(1) vision_helper_test_$(1)
endef
$(foreach config,release debug reldebug,$(eval $(call OFFICE_CONVERSION_TEST,$(config))))
endif
