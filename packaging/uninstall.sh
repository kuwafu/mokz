#!/usr/bin/env bash
set -euo pipefail

if [ "$EUID" -ne 0 ]; then
  echo "エラー: root権限で実行してください (例: sudo ./uninstall.sh)"
  exit 1
fi

for dir in /usr/lib/x86_64-linux-gnu/fcitx5 /usr/lib64/fcitx5 /usr/lib/fcitx5; do
  rm -f "${dir}/libmokz.so"
done

rm -f /usr/share/fcitx5/addon/mokz.conf
rm -f /usr/share/fcitx5/inputmethod/mokz.conf
rm -f /usr/bin/mokz
rm -f /usr/local/bin/mokz
rm -f /usr/libexec/ibus-engine-mokz
rm -f /usr/local/libexec/ibus-engine-mokz
rm -f /usr/share/ibus/component/mokz.xml
rm -f /usr/local/share/ibus/component/mokz.xml
rm -f /usr/share/icons/hicolor/scalable/apps/mokz.svg
for sz in 16 24 32 48 64 128 256; do
  rm -f "/usr/share/icons/hicolor/${sz}x${sz}/apps/mokz.png"
done
rm -rf /usr/share/fcitx5/mokz
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true
fi

# ユーザー設定・学習データ・ユーザー辞書は削除しない
echo "アンインストール完了（設定は ~/.config/mokz/config.ini、ユーザー学習データ・ユーザー辞書は ~/.local/share/fcitx5/mokz に残っています）。"
