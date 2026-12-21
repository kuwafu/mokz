# Mokz for Linux — ソースコード配布版

お使いの環境（Ubuntu 22.04 / 24.04 / Fedora / Arch Linux 等）のコンパイラ・glibc に合わせてローカルビルド＆インストールするためのソース配布パッケージです。
`marisa-trie` のソースおよび辞書・モデルバイナリ（`data/`）を同梱しています。

## 1. ビルドに必要なパッケージの導入

- Debian / Ubuntu 系:

    sudo apt update && sudo apt install -y build-essential cmake pkg-config libfcitx5core-dev fcitx5 libibus-1.0-dev libglib2.0-dev

- Fedora 系:

    sudo dnf install -y gcc-c++ cmake make pkgconf-pkg-config fcitx5 fcitx5-devel ibus-devel glib2-devel

- Arch Linux 系:

    sudo pacman -S --needed base-devel cmake pkgconf fcitx5 ibus

## 2. ビルド ＆ インストール

    tar -xzf mokz-v<VERSION>-source.tar.gz
    cd mokz-v<VERSION>-source
    sudo ./build_and_install.sh

- **Fcitx5**: X11 環境は `fcitx5 -r -d`、Wayland 環境は**ログアウト → 再ログイン**後、Fcitx5 設定から「Mokz」を追加してください。
- **IBus**: 一般ユーザー権限で `ibus write-cache && ibus restart` を実行し、GNOME / IBus 設定から「日本語 → Mokz」を追加してください。
- **設定変更**: `mokz config`（`--profile mozc|msime` / `--user-dict on|off` / `--learning on|off` / `--show` / `--reset`）。

## 3. アンインストール

    sudo ./uninstall.sh

※ 設定（`~/.config/mokz/config.ini`）およびユーザー辞書・学習データ（`~/.local/share/fcitx5/mokz`）は保持されます。不要な場合は手動で削除してください。
