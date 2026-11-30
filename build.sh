#!/bin/sh
# Build, test and install the OBS plugin (and the goggles-send tool).
#   ./build.sh            build + test + install the plugin for the current user
#   ./build.sh --no-install
# Needs a C compiler (macOS: `xcode-select --install`). If cmake isn't on
# PATH, a private copy is installed into .venv with Python's pip.
set -eu
cd "$(dirname "$0")"

if ! command -v cmake >/dev/null 2>&1; then
	if [ ! -x .venv/bin/cmake ]; then
		echo "cmake not found; installing a private copy into .venv ..."
		python3 -m venv .venv
		.venv/bin/pip install --quiet cmake
	fi
	PATH="$PWD/.venv/bin:$PATH"
fi

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
(cd build && ctest --output-on-failure)

if [ "${1:-}" != "--no-install" ]; then
	cmake --install build --component plugin
	echo
	echo "Installed. Restart OBS, then use Tools > DJI Goggles: Start / Stop."
	echo "CLI tool: build/goggles-send"
fi
