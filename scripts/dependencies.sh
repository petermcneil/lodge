#!/usr/bin/env bash

set -e

printDash() {
    printf "%$(tput cols)s" | tr ' ' '-'
}

printSystem() {
    printDash
    printf '%s%s\n' "OS:           " "$1"
    printf "%s%s\n" "Package Manager: " "$2"
    printDash
}

install_uv() {
    echo "Checking for uv..."
    if command -v uv &> /dev/null; then
        echo "uv already installed: $(uv --version)"
        return 0
    fi

    echo "Installing uv..."
    curl -LsSf https://astral.sh/uv/install.sh | sh

    # Source uv env to make it available in current shell
    export PATH="$HOME/.local/bin:$PATH"

    if ! command -v uv &> /dev/null; then
        echo "ERROR: uv installation failed"
        exit 1
    fi

    echo "uv installed: $(uv --version)"
}

setup_venv() {
    echo "Setting up Python virtual environment..."

    if [ -d ".venv" ]; then
        echo "Virtual environment already exists"
    else
        echo "Creating virtual environment..."
        uv venv
    fi

    echo "Installing Python dependencies..."
    uv pip install -r pyproject.toml

    echo ""
    echo "✅ Python environment ready!"
    echo "To activate: source .venv/bin/activate"
}

install_conan() {
    install_uv
    setup_venv

    echo "Checking for Conan..."
    if [ -f ".venv/bin/conan" ]; then
        echo "Conan installed: $(.venv/bin/conan --version)"
    else
        echo "ERROR: Conan installation failed"
        exit 1
    fi
}

# Detect OS
if [[ "$OSTYPE" == "darwin"* ]]; then
    printSystem "macOS" "Homebrew"

    # Check if Homebrew is installed
    if ! command -v brew &> /dev/null; then
        echo "ERROR: Homebrew not found. Please install from https://brew.sh"
        exit 1
    fi

    echo "Updating Homebrew..."
    brew update

    printDash
    echo "Installing build dependencies..."
    brew install cmake python3

    install_conan

    echo ""
    printDash
    echo "✅ macOS dependencies installed successfully!"
    echo ""
    echo "Next steps:"
    echo "  1. Activate venv:    source .venv/bin/activate"
    echo "  2. Run: make deps    (to install C++ libraries via Conan)"
    echo "  3. Run: make build   (to build the project)"
    printDash

elif [[ "$OSTYPE" == "linux-gnu"* ]]; then
    if [ ! -f /run/.containerenv ] && [ ! -f /.dockerenv ] && \
       { [ -e /run/ostree-booted ] || grep -qi "bazzite\|silverblue\|kinoite\|aurora\|bluefin" /etc/os-release 2>/dev/null; }; then
        # Immutable Fedora-based desktops (Bazzite, Silverblue, ...): the host cannot
        # use apt/dnf, so build inside an Ubuntu 24.04 distrobox (same as the Dockerfile).
        # Inside the container this script re-runs and takes the Ubuntu/Debian branch.
        BOX_NAME="${LODGE_BOX:-lodge-build}"
        printSystem "Immutable Fedora (Bazzite/Silverblue)" "distrobox ($BOX_NAME, Ubuntu 24.04)"

        if ! command -v distrobox &> /dev/null; then
            echo "ERROR: distrobox not found. It ships with Bazzite; otherwise install it first."
            exit 1
        fi

        if ! distrobox list 2>/dev/null | awk -F'|' '{gsub(/ /,"",$2); print $2}' | grep -qx "$BOX_NAME"; then
            echo "Creating distrobox '$BOX_NAME'..."
            distrobox create --yes --name "$BOX_NAME" --image docker.io/library/ubuntu:24.04
        else
            echo "Distrobox '$BOX_NAME' already exists"
        fi

        # The box shares $HOME; a checkout elsewhere is only visible under /run/host, so try both.
        SELF="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/dependencies.sh"
        distrobox enter "$BOX_NAME" -- bash -c 'if [ -f "$0" ]; then exec bash "$0"; else exec bash "/run/host$0"; fi' "$SELF"

        echo ""
        printDash
        echo "✅ Bazzite build environment ready!"
        echo ""
        echo "Run all make targets inside the box (home and repo are shared):"
        echo "  distrobox enter $BOX_NAME -- make build"
        echo "  distrobox enter $BOX_NAME -- make test"
        printDash

    elif grep -q "Ubuntu\|Debian" /etc/os-release 2>/dev/null; then
        printSystem "Ubuntu/Debian" "apt"

        echo "Updating package lists..."
        sudo apt update

        printDash
        echo "Installing build dependencies..."
        sudo apt install -y \
            build-essential \
            cmake \
            git \
            python3 \
            python3-pip \
            pkg-config \
            libva-dev \
            libvdpau-dev \
            libx264-dev \
            libx265-dev \
            nasm \
            libx11-dev \
            libx11-xcb-dev \
            libfontenc-dev \
            libice-dev \
            libsm-dev \
            libxau-dev \
            libxaw7-dev \
            libxcomposite-dev \
            libxcursor-dev \
            libxdamage-dev \
            libxext-dev \
            libxfixes-dev \
            libxi-dev \
            libxinerama-dev \
            libxkbfile-dev \
            libxmu-dev \
            libxmuu-dev \
            libxpm-dev \
            libxrandr-dev \
            libxrender-dev \
            libxres-dev \
            libxss-dev \
            libxt-dev \
            libxtst-dev \
            libxv-dev \
            libxvmc-dev \
            libxxf86vm-dev \
            libxcb1-dev \
            libxcb-glx0-dev \
            libxcb-render0-dev \
            libxcb-render-util0-dev \
            libxcb-shape0-dev \
            libxcb-randr0-dev \
            libxcb-image0-dev \
            libxcb-keysyms1-dev \
            libxcb-icccm4-dev \
            libxcb-sync-dev \
            libxcb-xfixes0-dev \
            libxcb-shm0-dev \
            libxcb-util-dev \
            libxcb-xinerama0-dev \
            libxcb-dri3-dev \
            libxcb-cursor-dev \
            libxcb-dri2-0-dev \
            libxcb-present-dev \
            libxcb-composite0-dev \
            libxcb-ewmh-dev \
            libxcb-res0-dev \
            libxcb-xkb-dev \
            uuid-dev

        install_conan

        echo ""
        printDash
        echo "✅ Ubuntu dependencies installed successfully!"
        echo ""
        echo "Next steps:"
        echo "  1. Activate venv:    source .venv/bin/activate"
        echo "  2. Run: make deps    (to install C++ libraries via Conan)"
        echo "  3. Run: make build   (to build the project)"
        printDash
    else
        echo "ERROR: Unsupported Linux distribution"
        echo "This script supports Ubuntu/Debian only"
        exit 1
    fi
else
    echo "ERROR: Unsupported operating system: $OSTYPE"
    echo "Supported: macOS, Ubuntu/Debian Linux"
    exit 1
fi
