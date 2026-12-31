# RAW 2DD FDD Block Manager (v0.1 / Untested Beta) — 起動・取扱説明・エラー対策マニュアル

本書は、配布パッケージの初回起動・OS 別セキュリティ解除・動かない場合のコマンド起動・対応機種・日常の使い方・エラー対策をまとめた総合マニュアルです。  
（基本理念および利用規約・ライセンスは **[README.md](./README.md)**、ソースコードからの自前ビルド手順はソースパッケージおよび GitHub 上の **BUILD_MANUAL.md** をご覧ください。）

---

## 1. 起動方法・初回セキュリティ設定・動かない場合の対処（OS 別）

**ビルド済みパッケージの利用時は、事前準備（開発ツールやライブラリの導入）およびインターネット接続は一切不要（オフライン・クローズド環境対応）です。**  
設定ファイルはアプリと同じフォルダの `Raw2DDManager.ini`（macOS は `Raw2DDManager.app` と同じフォルダ）に保存されます。

**※ 64-bit OS 専用（32-bit OS 非対応）**

| パッケージ名 | 対象環境 | 通常の起動方法 |
| :--- | :--- | :--- |
| `Raw2DDManager_v0.1_Win_x64_untested_beta` | Windows (x64 — Windows 11 で確認) | `Raw2DDManager.exe` をダブルクリック（UAC 確認で「はい」を選択） |
| `Raw2DDManager_v0.1_Linux_x64_untested_beta` | Linux (x64 — Ubuntu 24.04 で確認) | `run_raw2dd_manager.sh` を右クリック →「プログラムとして実行」（または端末から実行） |
| `Raw2DDManager_v0.1_Linux_arm64_untested_beta` | Linux (arm64 — Ubuntu 24.04 で確認) | `run_raw2dd_manager.sh` を右クリック →「プログラムとして実行」（または端末から実行） |
| `Raw2DDManager_v0.1_macOS_arm64_untested_beta` | macOS (arm64: Apple Silicon — macOS 15.7.7 で確認) | 初回設定（下記）を行った上で `Raw2DDManager.app` を起動 |

### メモリ要件（空きメモリ目安）
- **最低動作環境（100枚目安）：** 空きメモリ **1 GB 以上**
- **推奨動作環境（1,000枚目安）：** 空きメモリ **4 GB 以上**（搭載メモリ **8 GB 以上**推奨）

※ 搭載メモリ 4 GB の環境では、OS 側の消費メモリにより 1,000 枚規模の読み込みが困難になる場合があります。  
※ フル書き込みされた 1,000 枚すべてを同梱した状態での動作は未検証です。

---

### Windows での初回起動と動かない場合の対処

ブラウザ等でダウンロードした ZIP を Windows 標準機能でそのまま展開すると、中の `.exe` にブロック属性（Mark of the Web）が引き継がれ、起動が止められる場合があります。

- **展開前の ZIP ブロック解除手順**（すでに展開済みのフォルダがある場合は一度削除してください）
  1. ダウンロードした元の **ZIP ファイルを右クリック →「プロパティ」** を開く。
  2. 「全般」タブ下部のセキュリティ欄にある **「許可する」にチェックを入れて「OK」** で閉じる（再度プロパティを開き、下部のセキュリティ警告欄が消えていれば解除完了）。
  3. 解除済みの ZIP を右クリック → **「すべて展開」** で展開し、中の `Raw2DDManager.exe` を実行する。

- **通常起動で動かない場合の起動方法**
  - `Raw2DDManager.exe` を **右クリック →「管理者として実行」** で起動してください。
  - コマンドプロンプトまたは PowerShell（「管理者として実行」）から起動する場合は、`<展開先フォルダのフルパス>` をご自身の展開先フォルダ（例: `C:\Tools\Raw2DDManager_v0.1_Win_x64_untested_beta`）に置き換えて実行します。

        cd /d "<展開先フォルダのフルパス>"
        .\Raw2DDManager.exe

- **解除チェックが出ない・それでも実行できない場合（Smart App Control に関する警告）**
  - ファイルの取得経路やサードパーティ製解凍ソフト（7-Zip 等）、OS のポリシー設定によっては、プロパティに「許可する」が表示されない場合があります。
  - Microsoft Defender SmartScreen の保護画面が表示された場合は、内容を確認の上「詳細情報」→「実行」で起動できる場合がありますが、Windows 11 の **「スマート アプリ コントロール（Smart App Control）」が「オン」** の環境では、ZIP のブロック解除を行っても未署名バイナリは実行できません。
  - スマート アプリ コントロールには特定のアプリだけを例外許可する機能がなく、「オフ」にすると **PC 全体の未署名・不審アプリに対する保護が無効化** され、Windows 11 の状態によっては **OS のクリーンインストールを行わない限り二度と「オン」に戻せない場合** があります。本ツールの実行のみを目的に安易にオフへ変更することは推奨しません（設定変更は利用者自身の責任において判断してください）。

---

### macOS での初回起動・フルディスクアクセス設定と動かない場合のコマンド

macOS では、① 未公証アプリの初回ブロック解除（Gatekeeper）と、② USB メモリ等の物理セクタ（`/dev/rdisk*`）へ直接書き込むための **「フルディスクアクセス」許可** の 2 つが必要です。

- **持ち運び時の注意**: Windows / Linux / NAS 等を経由して別の Mac へコピーする場合は、展開後のフォルダではなく **必ず `.zip` のままコピーし、使用する Mac 上で展開** してください（他 OS 上で展開・生フォルダコピーすると `.app` 内部のシンボリックリンク・実行権限・署名が壊れて起動できなくなります。Mac 上で再圧縮する場合は Finder の右クリック「圧縮」または `ditto -c -k --sequesterRsrc --keepParent` を使用してください）。

- **ターミナルで展開先フォルダへ移動する共通手順（環境差の吸収）**  
  ユーザー名・配置場所（デスクトップ／ダウンロード等）・スペースを含むフォルダ名（`Raw2DDManager_v0.1_macOS_arm64_untested_beta 2` 等）は環境ごとに異なります。フルパスを手入力する代わりに、以下のいずれかで **「`Raw2DDManager.app` が入っている親フォルダ」** へ移動すると、その後のコマンドを全環境共通のまま実行できます。
  - **方法 A**: Finder で `Raw2DDManager.app` が入っている親フォルダを右クリック → **「フォルダに新規ターミナル」** を選ぶ。
  - **方法 B**: ターミナルを開き、引用符（`"`）を付けずに `cd `（`cd` の後ろに半角スペース 1 つ）とだけ入力してから、Finder から **`Raw2DDManager.app` が入っている親フォルダ** をターミナル画面へドラッグ＆ドロップし、Enter キーを押す（※先に `"` を入力してからドラッグ＆ドロップすると `\ ` が混入して `no such file or directory` エラーになるため、`"` は付けないでください）。

- **初回手順 1：Gatekeeper 隔離属性の解除**  
  上記の共通手順で `Raw2DDManager.app` があるフォルダへ移動した状態で、以下のコマンドを貼り付けて Enter を押します（または「システム設定 → プライバシーとセキュリティ → このまま開く」から許可します）。

      xattr -cr ./Raw2DDManager.app

- **初回手順 2：「フルディスクアクセス」の許可（USB の初期化・書き込みに必須）**  
  これを設定しないと、管理者パスワードを入力しても macOS の保護機能（TCC）により `/dev/rdisk*` への書き込みが `Operation not permitted` で拒否されます。
  1. **「システム設定」→「プライバシーとセキュリティ」→「フルディスクアクセス」** を開く。
  2. 一覧下部の **`+` ボタン** を押し（または Finder から `Raw2DDManager.app` を一覧へドラッグ＆ドロップし）、**`Raw2DDManager`** を追加してスイッチを **オン** にする。  
     ※アップデートや再ビルドで `Raw2DDManager.app` を新しいものに置き換えた場合は、古い署名の登録が残っていると拒否されるため、一覧の `Raw2DDManager` を一度選んで **`-` ボタンで削除してから `+` で追加し直して** ください。
  3. すでにアプリを起動していた場合は一度終了し、`Raw2DDManager.app` をダブルクリックして起動する（起動時のパスワードダイアログで Mac のログインパスワードを入力します）。

- **通常起動で動かない場合（`Operation not permitted` が解消しない場合等）のコマンド直接起動**
  1. 「システム設定」→「プライバシーとセキュリティ」→「フルディスクアクセス」で **「ターミナル」** のスイッチを **オン** にし、ターミナルを一度 **`Command + Q` で完全終了** して開き直す。
  2. 上記の共通手順で `Raw2DDManager.app` が入っている親フォルダへ移動し、以下の固定コマンドを実行する（`Password:` と出たら Mac のログインパスワードを入力して Enter を押します。入力中の文字は画面に表示されません）。

         sudo ./Raw2DDManager.app/Contents/MacOS/Raw2DDManager

  - **フルパス 1 行で直接指定したい場合**: 下の `<展開先フォルダのフルパス>` の部分を、お使いの環境の実際のパス（例: `/Users/あなたのユーザー名/Downloads/Raw2DDManager_v0.1_macOS_arm64_untested_beta`）に置き換えて実行してください。

        sudo "<展開先フォルダのフルパス>/Raw2DDManager.app/Contents/MacOS/Raw2DDManager"

  - **補足**: `sudo` でアプリ本体を直接管理者起動している間は、macOS のセキュリティ仕様により Finder からのドラッグ＆ドロップが受け付けられません。アプリ画面内のボタン（「選択した仮想FDにファイルを追加」「イメージ焼付」「編集中データを外部へ保存」「ドライブ内データを外部へ保存」「専用の .abe 読み込み」等、またはスロット一覧右クリックの「復元（上書き）」「復元（挿入）」）からファイル選択ダイアログを開いて操作してください。

---

### Linux での起動と動かない場合のコマンド

通常は展開したフォルダ内の `run_raw2dd_manager.sh` を右クリック →「プログラムとして実行」（または端末から実行）するだけで起動し、Polkit（`pkexec`）のパスワード認証ダイアログが表示されます。

通常起動で動かない場合は、展開先フォルダ（`run_raw2dd_manager.sh` があるフォルダ）の空白部分を右クリック → **「端末で開く」**（または端末で `cd "<展開先フォルダのフルパス>"` を実行して移動）した上で、以下の順にお試しください。

- **FAT32 / exFAT 経由等で実行権限が外れている場合・右クリック実行メニューがない場合・Polkit 認証ダイアログが出ない場合（推奨：GUI は通常ユーザーのままワーカーのみ端末 `sudo` 昇格）**  
  Polkit がない環境でも、端末から直接実行すれば端末上で `sudo` パスワード入力へ自動フォールバックし、Wayland / X11 の画面接続とドラッグ＆ドロップを維持したまま起動できます。

      chmod +x ./run_raw2dd_manager.sh ./Raw2DDManager && ./run_raw2dd_manager.sh

- **上記でも昇格できない場合の最終手段（アプリ全体を `sudo` 直接起動）**  
  ※GUI 本体ごと `root` で起動するためファイルマネージャーからのドラッグ＆ドロップは使えず、Wayland 環境では画面接続が拒否される場合があります（主に X11 環境向け）。

      chmod +x ./run_raw2dd_manager.sh ./Raw2DDManager && sudo ./run_raw2dd_manager.sh

---

## 2. 対応・非対応機種

### 対応調整中機種（理論のみ実装・実機未検証）
- **GOTEK SFRM72-TU100 / SFRM72-TU100K 系**（`SFRM72-U100` 表記を含む、純正ファームウェアの 2DD・1MB 境界 RAW ブロック方式モデル／実機未所持のためチップセットおよび実機での動作は未検証）

### 非対応機種（未検証ですが仕様上不可能と思われます）
- **GOTEK FU系**（FAT32 フォルダ／イメージを本体内蔵フラッシュメモリへキャッシュ・FAT12 変換する方式）
- **GOTEK DU系**（FAT32 フォーマット済み USB メモリ＋本体内蔵メモリ転送方式）
- FAT32 フォーマット済み USB メモリ上にイメージファイルを並べるカスタムファームウェア方式（FlashFloppy / HxC 等）

> **実機未検証ベータ版に関する注記**  
> 本ツール（2DD / 1MB ブロック境界仕様）は `Raw2HDManager`（1.5MB 境界で実機検証済み）のアーキテクチャを基に 1MB 境界・2DD 専用として理論実装したものであり、2DD 専用エミュレーター実機および 2DD 搭載機器での物理動作検証はまだ行われていません。必ず事前バックアップの上で検証してください。

---

## 3. 使い方のポイント

- **USB メモリ挿入時の注意**: RAW ブロック管理の USB メモリを PC に挿した際、OS が「フォーマットする必要があります」「読み取れません」と表示した場合は**必ずキャンセル（無視）**してください（OS 標準機能でフォーマットするとデータが消去されます）。
- **起動とドライブ接続**: アプリを起動し、必要に応じて言語（日本語／英語）や「文字サイズ:」を調整した上で、画面上部の「対象ドライブ (USB/SD):」から対象ドライブを選択して **「接続」** を押します（一覧に表示されない場合は **「更新」** を押します）。
- **新品・別用途 USB の初回準備**: **「初期化（仮想FD初期セットアップ）モード」** タブで、**先頭ブロック（`000`）1個**の 2DD フォーマット規格（`Win/DOS 2DD (720KB)` / `PC-98 2DD (640KB)`）と初期ラベルを指定し、**「初期化（仮想FD化）実行」** を押して初期化します（2個目以降のスロット追加は「仮想FD編集モード」タブで行います）。
- **普段のファイル出し入れ**: **「仮想FD編集モード」** タブ上部の **「規格:」**（`Win/DOS 2DD (720KB)` / `PC-98 2DD (640KB)`）を選び、スロット（`000`〜`999`）の追加・選択や、ファイルのドラッグ＆ドロップ出し入れ（または **「イメージ焼付」** による 2DD イメージの焼き込み）を行います。作業後に **「全仮想FD設定反映 (上書き)」** を押すと実ドライブへ反映されます（反映する前であれば元に戻せます）。
- **バックアップ・複製・実 FDD 連携**: **「バックアップモード」**・**「復元・複製モード」** タブから、全スロットの一括保存（`.abe`：All Block Early）、別 USB メモリへの丸ごと複製、USB 接続の実 FDD からのイメージ吸い出し（読み取り専用）を行えます。

---

## 4. 主な機能

- **2DD マルチ規格対応（2 規格＋非標準 IPL / 1.0MB 境界）**
  - Win/DOS 2DD (720KB) / PC-98 2DD (640KB)
  - 個別イメージの焼付・D&D・ファイル復元時（単体・複数枚対応）のみ、使用容量および使用セクタ位置が 2DD 領域未満に収まる標準 FAT12 2HD イメージ（1.44MB → 720KB / 1.25MB → 640KB）を自動変換して取り込み（境界ぴったり・容量超過・後半セクタ使用・PC-98 後半ブートセクタ機械語あり・`.abe` 展開や物理 USB 直読時の 2HD 混入、および 2HD 用 `.aba` アーカイブは自動拒否）
  - 非標準・独自 IPL ブートディスク（720KB 以下）の保護読み込み・スロット焼き付け
- **仮想 FD スロット管理（最大 1,000 スロット / 000〜999）**
  - 初期セットアップ（既存パーティション消去＋スロット 000 作成）
  - 末尾追加・挿入・複製・削除（前詰め）・上下移動・未フォーマット化・ボリュームラベル変更
  - 仮想 FD 内部の FAT12 ファイル／フォルダ編集（ドラッグ＆ドロップ追加、抽出、コピー＆ペースト、別スロット移動、8.3 形式・MS-DOS パス長チェック、列クリックソート［名前／拡張子／サイズ／配置LBAセクタ／種類］、物理配置 LBA セクタ・断片化表示、右クリックからの指定 LBA セクタ移動・前詰め配置［複数選択時は表示順で連続前詰め］）
  - 履歴管理（Undo / Redo）と一括反映（速度優先モード／正確性優先モード切替）
- **ディスクイメージ焼き付け・吸い出し**
  - `.img` / `.ima` / `.hdm` / `.2dd` / `.bin` / `.hfe`（v1/v3 MFM 復号対応）のスロット焼き付け
  - 実機 USB-FDD からの生セクタ吸い出し（読み取り専用・`.img` 出力）
- **バックアップ・復元・大量複製**
  - 全ブロック一括アーカイブ（`.abe`：All Block Early）での保存・復元
  - 選択スロットの個別保存（`.img` 無圧縮生イメージ）
  - `.abe` またはマスター USB からのクリーン書き込み・連続大量複製モード
- **UI・操作性・安全設計**
  - 日本語 / English リアルタイム切替（`Lang / 言語:`）、文字サイズ動的変更（8〜24pt）
  - 設定ファイルはアプリと同じフォルダ内の `Raw2DDManager.ini`（macOS は `.app` と同一フォルダ）に保存
  - 誤操作防止ガード（システムディスク・基板実装 eMMC 除外、固定ディスク属性および USB 外付け HDD/SSD 除外、3MB 以下の実機 FDD 誤認識防止、安全な取り外し処理）

---

## 5. エラー対策・注意事項・既知の仕様

- **macOS で `ドライブを書き込みモードで開けません (/dev/rdiskN): Operation not permitted` が出る場合**
  - macOS の「フルディスクアクセス」で `Raw2DDManager.app`（ターミナル起動時は「ターミナル」）が許可されていないか、`.app` の更新・再ビルド後に古い登録が残っている場合に発生します。上記「1. macOS での初回起動・フルディスクアクセス設定と動かない場合のコマンド」の手順で許可し直してからアプリを再起動してください。

- **macOS 標準の「ディスクユーティリティ」で `コール側のプロセスまたはユーザにはこの操作を実行するのに必要なアクセス権がありません` と出て USB メモリを通常フォーマットへ戻せない・消去できない場合**
  - 本ツールで仮想 FD 化するだけであれば Mac 標準での事前フォーマットは不要ですが、USB メモリを通常の PC 用フォーマットへ戻したい場合に macOS 標準の「ディスクユーティリティ.app」でこの権限エラーが出たときは、以下の手順でターミナルから初期化できます。
  1. `Raw2DDManager.app` が起動している場合は先に終了する（接続中は自動再マウント抑止が働いているため）。
  2. 「システム設定」→「プライバシーとセキュリティ」→「フルディスクアクセス」で **「ターミナル」** がオンになっていることを確認し、ターミナルを開いて外付け物理ドライブの番号を確認する。

         diskutil list external physical

  3. 表示された一覧から **`(external, physical)`** と記載された対象 USB メモリの容量とディスク番号（`/dev/disk2` や `/dev/disk5` など、**接続状況によって番号が変わります**）を確認し、下のコマンド末尾の **`/dev/diskN` の `N` を必ず手順 2 で確認した番号に置き換えて** 実行する（※番号を間違えると別の外付けドライブが消去されるため必ず確認してください）。
     - 一般的な USB メモリ標準（FAT32 / MBR）で初期化する場合：

           sudo diskutil eraseDisk FAT32 UNTITLED MBRFormat /dev/diskN

     - 大容量 USB メモリ向け（ExFAT / MBR）で初期化する場合：

           sudo diskutil eraseDisk ExFAT UNTITLED MBRFormat /dev/diskN

- **物理ドライブへの直接書き込み:** 本ツールは USB メモリ／SD カードの物理セクタへ直接書き込みを行います。対象ドライブの選択ミスには十分ご注意ください。
- **Windows の `SYSTEM~1` フォルダ:** 仮想 FD 化した USB を Windows PC に接続すると、先頭スロット（000）に Windows が管理フォルダ（`SYSTEM~1` 等）を自動生成することがあります。実機や通常利用で不要な場合は本ツール上から削除して問題ありません。
- **拡張子の扱い:** 全ブロック一括バックアップは `.abe`、単体スロット保存は `.img` を使用します。誤操作防止のため、汎用圧縮ファイル（`.zip` / `.7z` / `.rar` 等）の直接読み込みは拒否されます。
- **古い OS 等でのソースビルド:** 配布バイナリの対象環境より古い OS 等で使用する場合は、ソースパッケージ同梱（または GitHub リポジトリ上）の **BUILD_MANUAL.md** の手順に従ってソースコードからビルドしてください。

---

<a id="english"></a>

---

# RAW 2DD FDD Block Manager (v0.1 / Untested Beta) — Startup, User Manual & Troubleshooting (English)

This manual covers first-time launch, per-OS security setup, fallback terminal launch commands, hardware compatibility, daily usage, and troubleshooting.  
(For design philosophy and license terms, see **[README.md](./README.md)**; for building from source, see **BUILD_MANUAL.md** in the source package or GitHub repository.)

---

## 1. Startup Guide, First-Time Security Setup & Fallback Commands (Per OS)

**No development tools, external libraries, or internet connection are required to run packaged builds (fully offline / air-gapped ready).**  
Settings are saved to `Raw2DDManager.ini` in the application folder (next to `Raw2DDManager.app` on macOS).

***64-bit OS only (32-bit OS is not supported)***

| Package | Target Platform | Normal Launch |
| :--- | :--- | :--- |
| `Raw2DDManager_v0.1_Win_x64_untested_beta` | Windows (x64 — Tested on Windows 11) | Double-click `Raw2DDManager.exe` (accept the UAC prompt) |
| `Raw2DDManager_v0.1_Linux_x64_untested_beta` | Linux (x64 — Tested on Ubuntu 24.04) | Right-click `run_raw2dd_manager.sh` → Run as a Program (or run in terminal) |
| `Raw2DDManager_v0.1_Linux_arm64_untested_beta` | Linux (arm64 — Tested on Ubuntu 24.04) | Right-click `run_raw2dd_manager.sh` → Run as a Program (or run in terminal) |
| `Raw2DDManager_v0.1_macOS_arm64_untested_beta` | macOS (arm64: Apple Silicon — Tested on macOS 15.7.7) | Complete the first-time setup below, then open `Raw2DDManager.app` |

### Memory Requirements (Available RAM)
- **Minimum (approx. 100 disks):** **1 GB or more** of available RAM
- **Recommended (approx. 1,000 disks):** **4 GB or more** of available RAM (**8 GB+** total system RAM recommended)

*Note: On systems with 4 GB of total RAM, loading 1,000 slots may fail due to OS memory usage.*  
*Note: Operation with a full set of 1,000 fully written disk images bundled together has not been verified.*

---

### Windows: First-Time Launch & Fallback Steps

Extracting a downloaded `.zip` directly with Windows Explorer propagates the security block (Mark of the Web) to `.exe` files inside, which may block launching.

- **Unblocking Before Extraction** (if already extracted, delete the extracted folder first)
  1. **Right-click the downloaded `.zip` file → "Properties"**.
  2. At the bottom of the **General** tab, check **"Unblock"** under Security and click **OK** (reopen Properties to confirm the warning is gone).
  3. Right-click the `.zip` → **"Extract All"**, then launch `Raw2DDManager.exe`.

- **Fallback Launch When Double-Click Fails**
  - **Right-click `Raw2DDManager.exe` → "Run as administrator"**.
  - To launch from an elevated Command Prompt or PowerShell ("Run as administrator"), replace `<Full path to extracted folder>` with your actual folder path (for example `C:\Tools\Raw2DDManager_v0.1_Win_x64_untested_beta`):

        cd /d "<Full path to extracted folder>"
        .\Raw2DDManager.exe

- **SmartScreen & Smart App Control Warning**
  - Depending on how the archive was obtained, third-party archivers (7-Zip, etc.), or system policies, the "Unblock" checkbox may not appear.
  - If Microsoft Defender SmartScreen appears, clicking "More info" → "Run anyway" may allow execution; however, if Windows 11 **Smart App Control** is **On**, unsigned binaries are blocked even after unblocking the `.zip`.
  - Smart App Control does **not** support per-app exceptions; turning it **Off** disables protection system-wide and **may not be reversible without resetting or clean-installing Windows**. Turning off Smart App Control solely to run this utility is **not recommended** (any OS security changes are strictly at your own risk).

---

### macOS: First-Time Launch, Full Disk Access & Fallback Terminal Commands

On macOS, two one-time permissions are required: (1) clearing the Gatekeeper quarantine attribute on the ad-hoc signed `.app`, and (2) granting **Full Disk Access** so macOS TCC allows raw sector writes to `/dev/rdisk*`.

- **Transfer Note**: When copying via Windows, Linux, or NAS, **always copy the `.zip` archive as-is and extract it on the target Mac** (copying an unpacked `.app` across non-macOS filesystems breaks internal symlinks, execute bits, and code signatures; if re-compressing on macOS, use Finder's "Compress" or `ditto -c -k --sequesterRsrc --keepParent`).

- **How to Open Terminal in Your Extracted Folder (Handling Environment-Specific Paths & Spaces)**  
  Usernames, folder locations (`Downloads`, `Desktop`, etc.), and folder names containing spaces (such as `Raw2DDManager_v0.1_macOS_arm64_untested_beta 2`) vary per Mac. Use either method below to move into **the parent folder containing `Raw2DDManager.app`**, so all subsequent commands work identically without editing paths:
  - **Method A**: In Finder, right-click the parent folder containing `Raw2DDManager.app` → select **"New Terminal at Folder"**.
  - **Method B**: Open Terminal, type `cd ` (`cd` followed by one space, **without** typing quotes `"`), drag and drop **the parent folder containing `Raw2DDManager.app`** from Finder into Terminal, and press Enter (do not type `"` before dragging, or Terminal's backslash-escaping `\ ` will be treated literally and cause `no such file or directory`).

- **First-Time Step 1: Clear Gatekeeper Quarantine**  
  After moving to the folder containing `Raw2DDManager.app` as shown above, run:

      xattr -cr ./Raw2DDManager.app

- **First-Time Step 2: Grant "Full Disk Access" (Required for USB Initialization & Writes)**  
  Without Full Disk Access, macOS TCC blocks `/dev/rdisk*` writes with `Operation not permitted` even after administrator password entry.
  1. Open **System Settings → Privacy & Security → Full Disk Access**.
  2. Click **`+`** at the bottom (or drag `Raw2DDManager.app` into the list), add **`Raw2DDManager`**, and switch it **On**.
     * If you update or rebuild `Raw2DDManager.app`, select the old `Raw2DDManager` entry, remove it with **`-`**, and add the new `.app` again with **`+`** so macOS updates the code signature hash.
  3. Quit the app if it was already open, then launch `Raw2DDManager.app` normally and enter your Mac login password when prompted.

- **Fallback Command When Normal Launch Fails (e.g., Persistent `Operation not permitted`)**
  1. Open **System Settings → Privacy & Security → Full Disk Access**, switch **"Terminal"** **On**, and fully quit (`Command + Q`) and reopen Terminal.
  2. Move into the parent folder containing `Raw2DDManager.app` using Method A or B above, then run (enter your Mac login password at `Password:`; characters are hidden while typing):

         sudo ./Raw2DDManager.app/Contents/MacOS/Raw2DDManager

  - **Single-Line Full-Path Alternative**: Replace `<Full path to extracted folder>` below with your actual directory path (for example `/Users/yourname/Downloads/Raw2DDManager_v0.1_macOS_arm64_untested_beta`):

        sudo "<Full path to extracted folder>/Raw2DDManager.app/Contents/MacOS/Raw2DDManager"

  - **Note**: While running the GUI directly under `sudo`, macOS blocks drag-and-drop from Finder into the elevated window; use the in-app file selection buttons (**Add Files to Active VFD**, **Burn Image**, **Save Current Edits**, **Save Raw Drive Data**, **Load Full Backup (.abe Only)**, or the slot context menu **Restore (Overwrite)** / **Restore (Insert)**) instead.

---

### Linux: Launch & Fallback Terminal Commands

Normally, right-click `run_raw2dd_manager.sh` → "Run as a Program" (or run it in a terminal) and authenticate via the Polkit (`pkexec`) prompt.

If normal launch fails, right-click inside the extracted folder → **"Open in Terminal"** (or run `cd "<Full path to extracted folder>"`), then try the commands below in order:

- **If execute permissions were lost (e.g., copied via FAT32/exFAT), your file manager has no "Run as a Program" menu, or your desktop has no Polkit authentication agent (Recommended: keeps GUI unprivileged for Wayland/X11 & Drag-and-Drop while elevating only the worker via terminal `sudo`)**

      chmod +x ./run_raw2dd_manager.sh ./Raw2DDManager && ./run_raw2dd_manager.sh

- **Last-resort direct `sudo` launch (elevates the entire GUI — disables Drag-and-Drop and may be rejected on strict Wayland sessions; mainly for X11)**

      chmod +x ./run_raw2dd_manager.sh ./Raw2DDManager && sudo ./run_raw2dd_manager.sh

---

## 2. Hardware Compatibility

### Target Hardware Under Adjustment (Theoretical Implementation Only — Untested on Physical Hardware)
- **GOTEK SFRM72-TU100 / SFRM72-TU100K series** (including `SFRM72-U100` listings — stock-firmware 2DD 1MB-stride RAW block models; chipset and physical hardware operation have not yet been verified due to lack of physical hardware)

### Unsupported Hardware (Unverified, Incompatible by Architecture)
- **GOTEK FU series** (models that cache FAT32 folders/images into internal flash memory with FAT12 conversion)
- **GOTEK DU series** (models that require a FAT32-formatted USB drive with internal flash memory transfer)
- Any FAT32 file-based setups (including custom firmware such as FlashFloppy or HxC)

> **Untested Beta Notice**  
> This 2DD / 1MB-stride utility is a theoretical adaptation of the hardware-verified `Raw2HDManager` (1.5MB-stride) architecture. It has not yet been tested on physical 2DD USB-FDD emulator hardware or 2DD host instruments. Always back up existing media before testing.

---

## 3. Usage Quick Guide

- **Cancel OS Format Prompts**: When inserting a RAW-block USB drive into your PC, Windows or macOS may prompt to format or initialize the disk. **Always click Cancel / Ignore** (formatting via the OS will erase your floppy slots).
- **Launch & Connect Drive**: Open the app, adjust the UI language (Japanese / English) or **Font:** size at the top if needed, select your drive under **Target Drive (USB/SD):**, and click **Connect** (click **Refresh** if it is not listed).
- **First-Time USB Initialization**: Open the **Initialize (Virtual FD Setup)** tab, select the 2DD format (`Win/DOS 2DD (720KB)` or `PC-98 2DD (640KB)`) and initial label for **only the first block (`000`)**, and click **Initialize (Convert to Virtual FD)** (additional slots from `001` onward are added in the **Virtual FD Editor** tab).
- **Daily File Management**: In the **Virtual FD Editor** tab, choose a format under **Format:** (`Win/DOS 2DD (720KB)` or `PC-98 2DD (640KB)`), add or select slots (`000`–`999`), drag & drop files in/out, or write 2DD floppy disk images via **Burn Image**. Click **Commit All to USB** when finished (all edits stay in memory and can be undone until committed).
- **Backup, Clone & Physical FDD**: Use the **Backup** and **Restore / Clone** tabs for full multi-slot archive backups (`.abe`: All Block Early), direct USB-to-USB cloning, or dumping disk images (read-only) from physical floppy disks via a USB FDD.

---

## 4. Key Features

- **Dedicated 2DD FAT12 Virtual Floppy Management (1.0MB RAW Block Stride)**
  - Supports IBM / DOS/V **2DD (720KB)** and NEC PC-98 **2DD (640KB)** formats aligned to 1.0MB (`0x100000`) physical slot boundaries, auto-converting standard FAT12 2HD (`1.44MB` / `1.25MB`) disk images on individual disk image Burn / D&D / File Restore (single or batch) only when both used capacity and sector positions fit strictly below 2DD limits, while rejecting upper-sector, boundary-full, custom upper-IPL, `.abe`/USB 2HD data, and 2HD `.aba` archives, and excluding system drives.
- **Safe In-Memory Slot & File Editing (`000`–`999`, up to 1,000 Slots)**
  - First-block (`000`) initialization with partition cleanup, adding/inserting/deleting/reordering slots and editing 11-character ASCII volume labels in RAM, FAT12 file & folder management via drag-and-drop (8.3 / Shift_JIS compatible), column-click sorting (Name / Ext / Size / LBA Sector / Type), physical LBA sector & fragmentation display, direct LBA sector relocation with overlap protection, single/multi-item **Pack to Front** (in current sorted display order), full **Undo / Redo**, and explicit **Commit All to USB** write protection (Speed / Accuracy modes).
- **Disk Image Burning & Physical USB-FDD Integration**
  - Direct slot image burning and export for raw disk images (`.img`, `.ima`, `.hdm`, `.2dd`, `.bin`) and **HFE (`.hfe`)** bitstream images, plus read-only direct sector dumping (`.img`) from USB-connected physical floppy drives.
- **Full Multi-Slot Backup & USB-to-USB Cloning**
  - Full multi-slot archive backup/restore (`.abe` — generic archives rejected to prevent misuse), individual slot image export (`.img`), and direct master-USB-to-USB clean cloning.
- **UI, Usability & Safety Design**
  - Instant Japanese / English switching, adjustable font sizes (8-24pt) saved to `Raw2DDManager.ini` in the application folder, privilege separation for physical drive writes, and safety guards (system disk, soldered eMMC, fixed-disk / external USB HDD/SSD, and <=3MB physical FDD exclusion).

---

## 5. Troubleshooting, Notes & Known Specifications

- **macOS `Cannot open drive for writing (/dev/rdiskN): Operation not permitted`**
  - Caused by macOS TCC when `Raw2DDManager.app` (or `Terminal` when launching from Terminal) does not have **Full Disk Access** enabled, or when a rebuilt/updated `.app` still has a stale TCC entry. Re-grant Full Disk Access as described in Section 1 above and relaunch the app.

- **macOS Disk Utility Error `The calling process or user lacks the proper privileges to perform this operation` When Erasing a USB Drive**
  - Pre-formatting via macOS Disk Utility is **not** required before initializing a USB drive in `Raw2DDManager`. However, if you want to restore a USB drive to a normal PC format and macOS Disk Utility fails with this privilege error:
  1. Quit `Raw2DDManager.app` first (while connected, it suppresses OS auto-mounting).
  2. Ensure **"Terminal"** is enabled under **System Settings → Privacy & Security → Full Disk Access**, then list external physical drives:

         diskutil list external physical

  3. Confirm the capacity and disk identifier marked **`(external, physical)`** (such as `/dev/disk2` or `/dev/disk5` — **this number changes depending on connected devices**), and **replace `N` in `/dev/diskN` below with that exact number** (double-check the number to avoid erasing another external drive):
     - Standard cross-platform USB format (FAT32 / MBR):

           sudo diskutil eraseDisk FAT32 UNTITLED MBRFormat /dev/diskN

     - Large-capacity cross-platform USB format (ExFAT / MBR):

           sudo diskutil eraseDisk ExFAT UNTITLED MBRFormat /dev/diskN

- **Direct Physical Drive Access**: Because this utility writes directly to physical USB/SD sectors, selecting the wrong drive will overwrite data on that media; always double-check the selected target drive before executing writes.
- **Windows Behavior on First Slot (`000`)**: On Windows, inserting a RAW-block USB drive may cause the OS to automatically create an unneeded system folder (`SYSTEM~1` / `System Volume Information`) in the first slot (`000`). If unnecessary for your target hardware, you can delete it directly within this utility.
- **Backup Formats & Generic Compressed Archives**: Full multi-block backups use `.abe` and single-slot exports use `.img`; generic compressed archives (`.zip`, `.7z`, `.rar`, etc.) are rejected from direct loading to prevent misuse.
- **Building from Source for Older OS Versions**: To build from source, refer to **BUILD_MANUAL.md** in the source package or GitHub repository.
