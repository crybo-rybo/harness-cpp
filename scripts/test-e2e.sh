#!/usr/bin/env bash

# Build and run the public-API smoke against a live model server.
# Set HARNESS_E2E_BASE_URL and HARNESS_E2E_MODEL first. HARNESS_E2E_DIALECT
# selects openai (the default) or anthropic. HARNESS_E2E_API_KEY is optional for
# openai and required for anthropic, whose URL is the origin, e.g.
# https://api.anthropic.com.
# The smoke runs a streamed Agent::run() with one reflected tool round and a follow-up
# Agent::run() over the committed tool-call/result history, verifying tool invocation
# with expected arguments, streamed output, and the tool-only code. ctest and CI do
# not run it.

set -euo pipefail

: "${HARNESS_E2E_BASE_URL:?Set HARNESS_E2E_BASE_URL to the server URL}"
: "${HARNESS_E2E_MODEL:?Set HARNESS_E2E_MODEL to the model name}"

cd "$(dirname "${BASH_SOURCE[0]}")/.."
cmake --preset dev -DCMAKE_CXX_COMPILER="${CXX:-g++-16}"
cmake --build build/dev --target harness_e2e_smoke
build/dev/tests/e2e/harness_e2e_smoke
