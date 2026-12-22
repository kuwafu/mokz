============================================================
 Mokz Japanese IME for Windows (v{{VERSION}} / x64)
============================================================

非 LLM・GPU 不要・外部通信ゼロの完全ローカル日本語 IME です。
文章生成は行わず、辞書 + 4-gram 言語モデル + 品詞連接行列で候補生成し、
軽量識別モデル（Bi-CNN + GBDT、不在時は 2 層 INT8 GRU）で並び替えます。
64bit / 32bit アプリおよび Windows 11 AppContainer アプリに対応しています。

■ 同梱ファイル（ZIP 直下）
  install.bat      : インストール／上書き更新（自動で管理者昇格）
  uninstall.bat    : アンインストール（自動で管理者昇格）
  README.txt       : 本ファイル
  bin\             : サーバー・mokz_settings.exe・TSF DLL・mokz.exe・互換用 configure.bat/ps1・辞書データ一式

■ 対応環境
  Windows 10 / Windows 11 (64bit / x64)

■ インストール・更新手順
  1. ZIP ファイルを任意のフォルダへすべて展開してから実行してください。
  2. 展開フォルダ直下の「install.bat」をダブルクリックし、UAC で「はい」を選択します。
     ※ 旧バージョン導入済みの場合は mokz_server.exe を停止し、ロック中 DLL も
        退避してセットで原子差し替えします（失敗時はロールバック）。
  3. 対話実行時はインストール完了後に初期設定画面が開きます。
     （非対話／自動化時は bin\install.ps1 -NoWizard を使用）
  4. タスクバーの言語切替または Win + Space で「Mokz Japanese IME」を選択します。
     ※ 更新前から起動していたアプリに最新 DLL を反映するには、該当アプリの
        再起動または Windows からの再サインインを行ってください。

  インストール先 : C:\Program Files\Mokz
  設定・辞書     : %LOCALAPPDATA%\Mokz\config.ini, user_dict.tsv（学習履歴と同フォルダ）
  後からの設定   : スタートメニュー「Mokz 設定」、通知領域の Mokz アイコン
                   （ダブルクリック／右クリック）、C:\Program Files\Mokz\mokz_settings.exe、
                   または mokz.exe config（互換用 configure.bat も同梱）
                   （再インストール不要で反映。TSF DLL には UI を同梱しません）

■ 基本操作（既定プロファイル: mozc / 「Mokz 設定」または mokz.exe config で msime 切替可）
  半角/全角 / Alt + `   : 日本語（あ）⇔ 英数（A）切替（未確定文字を保持）
  Space                 : 変換開始（β: 候補窓閉）／次候補選択（γ: 候補窓開）
  Shift + Space         : 変換中（β/γ）は前候補選択（IDLE 中は半角スペース）
  Tab / Shift + Tab     : 入力中（α）は予測候補選択（η）、変換中は次／前候補
  Tab + 1〜9            : 候補表示中の番号選択確定（単体数字は通常入力）
  ← / →               : 文節移動（通常時は γ 維持。複数列グリッド時は端列越えで移動）
  Shift + ← / →       : フォーカス文節の境界伸縮
  Ctrl + ↓ / Ctrl + N   : 先頭文節のみ部分確定して継続
  Enter                 : 確定（mozc のアクション項目は展開。msime の γ は窓を閉じ β へ）
  BackSpace (β / γ)     : mozc は読み（α）へ全戻し
                          msime は β で確定前全文を漢字混じりのまま α へ展開し
                          末尾 1 字削除（B2 フラット編集・学習非汚染）、γ で窓を閉じ β へ
  Escape                : mozc は読みへ全戻し（Shift+Esc も同様）
                          msime は β で ε、γ で窓を閉じ β、ε で編集前へロールバック
  Shift + 英字 (A-Z)    : 未確定日本語を保持したまま一時英語入力モードへ切替
  F6 / F7 / F8 / F9 / F10: ひらがな / 全角カタカナ / 半角カタカナ / 全角英数 / 半角英数
  Ctrl + D / Ctrl + Delete (γ/η): 選択中の学習履歴候補を削除

■ アンインストール手順
  1. 展開フォルダ直下の「uninstall.bat」をダブルクリックします。
  2. UAC で「はい」を選択すると、サーバー停止・DLL 登録解除・
     C:\Program Files\Mokz の削除を行います。
  3. %LOCALAPPDATA%\Mokz の設定・辞書・学習履歴は保持されます。

■ ライセンス
  bin\LICENSE および bin\THIRD_PARTY_LICENSES.md を参照してください。
