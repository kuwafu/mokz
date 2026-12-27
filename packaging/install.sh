#!/usr/bin/env bash
set -euo pipefail

RAW_SCRIPT_DIR="$(dirname "${BASH_SOURCE[0]}")"
if [ -L "${BASH_SOURCE[0]}" ] || [ -L "$RAW_SCRIPT_DIR" ]; then
  echo "エラー: インストールスクリプトまたは展開元ディレクトリがシンボリックリンクのため中止しました。" >&2
  exit 1
fi
SCRIPT_DIR="$(cd "$RAW_SCRIPT_DIR" && pwd)"

if [ -n "$(find "$SCRIPT_DIR" -type l -print -quit)" ]; then
  echo "エラー: 展開元ディレクトリ (${SCRIPT_DIR}) にシンボリックリンクが含まれているため中止しました。" >&2
  exit 1
fi

if [ "$EUID" -ne 0 ]; then
  echo "エラー: root権限で実行してください (例: sudo ./install.sh)"
  exit 1
fi

DATA_DIR="/usr/share/fcitx5/mokz"
ADDON_CONF_DIR="/usr/share/fcitx5/addon"
IM_CONF_DIR="/usr/share/fcitx5/inputmethod"

INSTALLED_FCITX5=false
INSTALLED_IBUS=false
INSTALLED_CLI=false

# 1. Fcitx5 アドオン配置（Fcitx5 環境が存在する場合）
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

if [ -n "$ADDON_DIR" ] && [ -f "${SCRIPT_DIR}/libmokz.so" ]; then
  echo "Fcitx5 インストール先アドオンディレクトリ: ${ADDON_DIR}"
  install -d -m 755 "$ADDON_DIR" "$ADDON_CONF_DIR" "$IM_CONF_DIR"
  install -m 755 "${SCRIPT_DIR}/libmokz.so" "${ADDON_DIR}/libmokz.so"
  install -m 644 "${SCRIPT_DIR}/conf/addon/mokz.conf" "${ADDON_CONF_DIR}/mokz.conf"
  install -m 644 "${SCRIPT_DIR}/conf/inputmethod/mokz.conf" "${IM_CONF_DIR}/mokz.conf"
  INSTALLED_FCITX5=true
fi

# 2. IBus エンジン配置（アーカイブに ibus-engine-mokz が含まれる場合）
if [ -f "${SCRIPT_DIR}/ibus/ibus-engine-mokz" ] && [ -f "${SCRIPT_DIR}/ibus/mokz.xml" ]; then
  echo "IBus エンジンを /usr/libexec/ibus-engine-mokz へインストールします"
  install -d -m 755 /usr/libexec /usr/share/ibus/component
  install -m 755 "${SCRIPT_DIR}/ibus/ibus-engine-mokz" /usr/libexec/ibus-engine-mokz
  install -m 644 "${SCRIPT_DIR}/ibus/mokz.xml" /usr/share/ibus/component/mokz.xml
  INSTALLED_IBUS=true
fi

if [ "$INSTALLED_FCITX5" = false ] && [ "$INSTALLED_IBUS" = false ]; then
  echo "エラー: Fcitx5 または IBus のインストール対象が見つかりませんでした。fcitx5 または ibus をインストールしてください。" >&2
  exit 1
fi

# 3. 設定 CLI 配置（アーカイブに mokz が含まれる場合）
if [ -f "${SCRIPT_DIR}/mokz" ]; then
  echo "設定 CLI を /usr/bin/mokz へインストールします"
  install -d -m 755 /usr/bin
  install -m 755 "${SCRIPT_DIR}/mokz" /usr/bin/mokz
  INSTALLED_CLI=true
fi

# 4. 共通辞書・モデルデータ配置（Fcitx5 / IBus 共通参照先 /usr/share/fcitx5/mokz）
# 注意: 通常の上書き更新時もユーザーデータ（~/.config/mokz/config.ini・
#       ~/.local/share/fcitx5/mokz/ 配下の user_dict.tsv / history.bin / user_history.dat*）には一切触れない。
install -d -m 755 "$DATA_DIR"
for f in dict.bin kenlm.binary reranker.bin; do
  if [ ! -f "${SCRIPT_DIR}/data/${f}" ] || [ -L "${SCRIPT_DIR}/data/${f}" ]; then
    echo "エラー: 必須データファイル ${SCRIPT_DIR}/data/${f} が見つかりません。" >&2
    exit 1
  fi
  install -m 644 "${SCRIPT_DIR}/data/${f}" "${DATA_DIR}/${f}"
done
for f in connection.bin en_dict.bin bio_tagger.bin reranker_v2.bin; do
  if [ -f "${SCRIPT_DIR}/data/${f}" ] && [ ! -L "${SCRIPT_DIR}/data/${f}" ]; then
    install -m 644 "${SCRIPT_DIR}/data/${f}" "${DATA_DIR}/${f}"
  fi
done

# 5. アイコン配置（hicolor 既定: kelp、および 4 カラー SVG/PNG 同梱）
if [ -d "${SCRIPT_DIR}/icons" ]; then
  if [ -f "${SCRIPT_DIR}/icons/mokz-kelp.svg" ]; then
    install -d -m 755 /usr/share/icons/hicolor/scalable/apps
    install -m 644 "${SCRIPT_DIR}/icons/mokz-kelp.svg" /usr/share/icons/hicolor/scalable/apps/mokz.svg
  fi
  for sz in 16 24 32 48 64 128 256; do
    if [ -f "${SCRIPT_DIR}/icons/png/mokz-kelp-${sz}.png" ]; then
      install -d -m 755 "/usr/share/icons/hicolor/${sz}x${sz}/apps"
      install -m 644 "${SCRIPT_DIR}/icons/png/mokz-kelp-${sz}.png" \
        "/usr/share/icons/hicolor/${sz}x${sz}/apps/mokz.png"
    fi
  done
  install -d -m 755 "${DATA_DIR}/icons" "${DATA_DIR}/icons/png"
  for variant in kelp dark light mono; do
    if [ -f "${SCRIPT_DIR}/icons/mokz-${variant}.svg" ]; then
      install -m 644 "${SCRIPT_DIR}/icons/mokz-${variant}.svg" \
        "${DATA_DIR}/icons/mokz-${variant}.svg"
    fi
    for sz in 16 24 32 48 64 128 256; do
      if [ -f "${SCRIPT_DIR}/icons/png/mokz-${variant}-${sz}.png" ]; then
        install -m 644 "${SCRIPT_DIR}/icons/png/mokz-${variant}-${sz}.png" \
          "${DATA_DIR}/icons/png/mokz-${variant}-${sz}.png"
      fi
    done
  done
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true
  fi
fi

echo "インストール完了！"
if [ "$INSTALLED_FCITX5" = true ]; then
  echo "  - Fcitx5: X11環境は 'fcitx5 -r -d'、Wayland環境は再ログイン後、Fcitx5設定から『Mokz』を追加してください。"
fi
if [ "$INSTALLED_IBUS" = true ]; then
  echo "  - IBus  : 一般ユーザー権限で 'ibus write-cache && ibus restart' を実行し、GNOME/IBus設定から『日本語 → Mokz』を追加してください。"
fi
if [ "$INSTALLED_CLI" = true ]; then
  echo "  - 設定  : 'mokz config' でプロファイル (mozc / msime)・ユーザー辞書・学習機能を切り替えられます。"
fi
