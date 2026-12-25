#!/bin/bash
# Install VitaSDK in Arch WSL with the official vdpm bootstrap (github.com/vitasdk/vdpm).
set -euo pipefail
pacman -S --noconfirm --needed git curl tar bzip2 cmake make python >/dev/null
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"
if [ ! -x "$VITASDK/bin/arm-vita-eabi-gcc" ]; then
  rm -rf /tmp/vdpm
  git clone --depth 1 https://github.com/vitasdk/vdpm /tmp/vdpm
  cd /tmp/vdpm
  ./bootstrap-vitasdk.sh
fi
# Persist for future shells.
grep -q 'VITASDK=' /etc/profile.d/vitasdk.sh 2>/dev/null || \
  printf 'export VITASDK=/usr/local/vitasdk\nexport PATH="$VITASDK/bin:$PATH"\n' > /etc/profile.d/vitasdk.sh
arm-vita-eabi-gcc --version | head -1
ls "$VITASDK/bin" | grep -E '^vita-(elf-create|make-fself|mksfoex|pack-vpk)$'
