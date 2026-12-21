# Mokz for Linux (x86_64: Fcitx5 / IBus)

非 LLM・GPU 不要・外部通信ゼロの完全ローカル日本語 IME です。
文章生成は行わず、辞書 + 4-gram 言語モデル + 品詞連接行列で候補生成し、軽量識別モデル（Bi-CNN + GBDT、不在時は 2 層 INT8 GRU）で並び替えます。

## 対応環境
- アーキテクチャ: x86_64（`GruV1` は AVX-512 / AVX2+FMA / Scalar 自動判定、`CnnGbdtV2` はコンパイル時 SSE4.1 / AVX2 + Scalar フォールバック）
- フロントエンド: Fcitx5（`libmokz.so`）/ IBus（`ibus-engine-mokz`, 同梱時）
- 対応ディストロ: Debian / Ubuntu 系、Fedora 系、Arch Linux 系

## インストール方法

    tar -xzf mokz-v<VERSION>-x86_64.tar.gz
    cd mokz-v<VERSION>-x86_64
    sudo ./install.sh

- **Fcitx5**: X11 環境は `fcitx5 -r -d`、Wayland 環境（KDE Plasma 6 / GNOME / Hyprland 等）は**ログアウト → 再ログイン**後、Fcitx5 設定から「Mokz」を追加してください。
- **IBus**: 一般ユーザー権限で `ibus write-cache && ibus restart` を実行し、GNOME / IBus 設定から「日本語 → Mokz」を追加してください。

## 設定・ユーザー辞書

    mokz config                                    # 対話式ウィザード（TTY 専用）
    mokz config --profile mozc                     # mozc（既定）または msime
    mokz config --user-dict on --learning on       # 手動辞書 / 学習履歴の ON/OFF
    mokz config --show                             # 有効設定とパスの確認

- 設定ファイル: `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini`
- ユーザー辞書・学習データ: `$HOME/.local/share/fcitx5/mokz/`（`user_dict.tsv`）
- 再起動なしで、フォーカス獲得時等に自動反映されます。

## 主な操作仕様（既定プロファイル: `mozc`）
- `Space`: 連文節変換開始（`β`）→ 次候補展開（`γ`）。`Shift + Space` で前候補
- `Tab`: 予測候補選択（`η`）、`Enter`: 確定
- `BackSpace`（`β`/`γ`）: `mozc` は読み（`α`）へ全戻し、`msime` は `β` で文節末尾 1 字削除（`ε`）、`γ` で窓を閉じ `β` へ
- `Ctrl + D` / `Ctrl + Delete`（`γ`/`η`）: 選択中の学習履歴候補を削除
- `Shift + 英字`: 未確定日本語を保持したまま一時英語入力モードへ切替

## アンインストール方法

    sudo ./uninstall.sh

※ 設定（`~/.config/mokz/config.ini`）およびユーザー辞書・学習データ（`~/.local/share/fcitx5/mokz`）は保持されます。不要な場合は手動で削除してください。
