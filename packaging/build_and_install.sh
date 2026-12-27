#!/usr/bin/env bash
set -euo pipefail

if [ "$EUID" -ne 0 ]; then
  echo "エラー: root権限で実行してください (例: sudo ./build_and_install.sh)"
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

echo "=== 1. ローカル環境向けビルド ==="
rm -rf build
cmake -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DMOKZ_BUILD_IBUS=AUTO
cmake --build build -j

INSTALLED_FCITX5=false
INSTALLED_IBUS=false
INSTALLED_CLI=false

if [ -f build/libmokz.so ]; then
  strip --strip-unneeded build/libmokz.so

  ADDON_DIR=""
  if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists fcitx5; then
    LIBDIR="$(pkg-config --variable=libdir fcitx5 || true)"
    [ -n "$LIBDIR" ] && ADDON_DIR="${LIBDIR}/fcitx5"
  fi
  if [ -z "$ADDON_DIR" ]; then
    for dir in /usr/lib/x86_64-linux-gnu/fcitx5 /usr/lib64/fcitx5 /usr/lib/fcitx5; do
      if [ -d "$dir" ]; then
        ADDON_DIR="$dir"
        break
      fi
    done
  fi

  if [ -n "$ADDON_DIR" ]; then
    echo "Fcitx5 インストール先アドオンディレクトリ: ${ADDON_DIR}"
    install -d -m 755 "$ADDON_DIR" /usr/share/fcitx5/addon /usr/share/fcitx5/inputmethod
    install -m 755 "build/libmokz.so" "${ADDON_DIR}/libmokz.so"
    install -m 644 "build/packaging/conf/addon/mokz.conf" "/usr/share/fcitx5/addon/mokz.conf"
    install -m 644 "packaging/conf/inputmethod/mokz.conf" "/usr/share/fcitx5/inputmethod/mokz.conf"
    INSTALLED_FCITX5=true
  fi
fi

if [ -x build/ibus-engine-mokz ] && [ -f build/frontends/ibus/mokz.xml ]; then
  strip --strip-unneeded build/ibus-engine-mokz
  install -d -m 755 /usr/libexec /usr/share/ibus/component
  install -m 755 "build/ibus-engine-mokz" "/usr/libexec/ibus-engine-mokz"
  install -m 644 "build/frontends/ibus/mokz.xml" "/usr/share/ibus/component/mokz.xml"
  INSTALLED_IBUS=true
fi

if [ -x build/cli/mokz ]; then
  strip --strip-unneeded build/cli/mokz
  install -d -m 755 /usr/bin
  install -m 755 "build/cli/mokz" "/usr/bin/mokz"
  INSTALLED_CLI=true
fi

if [ "$INSTALLED_FCITX5" = false ] && [ "$INSTALLED_IBUS" = false ]; then
  echo "エラー: Fcitx5 / IBus いずれの配置先も検出できませんでした。" >&2
  exit 1
fi

# 注意: 通常の上書き更新時もユーザーデータ（~/.config/mokz/config.ini・
#       ~/.local/share/fcitx5/mokz/ 配下の user_dict.tsv / history.bin / user_history.dat*）には一切触れない。
DATA_DIR="/usr/share/fcitx5/mokz"
install -d -m 755 "$DATA_DIR"
cp -f --remove-destination "data/"* "${DATA_DIR}/"
chmod -R a+rX "$DATA_DIR"

if [ -d assets/icons ]; then
  if [ -f assets/icons/mokz-kelp.svg ]; then
    install -d -m 755 /usr/share/icons/hicolor/scalable/apps
    install -m 644 assets/icons/mokz-kelp.svg /usr/share/icons/hicolor/scalable/apps/mokz.svg
  fi
  for sz in 16 24 32 48 64 128 256; do
    if [ -f "assets/icons/png/mokz-kelp-${sz}.png" ]; then
      install -d -m 755 "/usr/share/icons/hicolor/${sz}x${sz}/apps"
      install -m 644 "assets/icons/png/mokz-kelp-${sz}.png" \
        "/usr/share/icons/hicolor/${sz}x${sz}/apps/mokz.png"
    fi
  done
  install -d -m 755 "${DATA_DIR}/icons"
  cp -rf assets/icons/* "${DATA_DIR}/icons/"
  chmod -R a+rX "${DATA_DIR}/icons"
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true
  fi
fi

echo "ビルド＆インストール完了！"
if [ "$INSTALLED_FCITX5" = true ]; then
  echo "  - Fcitx5: 一般ユーザー権限で 'fcitx5 -r -d' (Wayland は再ログイン)"
fi
if [ "$INSTALLED_IBUS" = true ]; then
  echo "  - IBus  : 一般ユーザー権限で 'ibus write-cache && ibus restart'"
fi
if [ "$INSTALLED_CLI" = true ]; then
  echo "  - 設定  : 'mokz config' でプロファイル (mozc / msime)・ユーザー辞書・学習機能を切り替えられます。"
fi
