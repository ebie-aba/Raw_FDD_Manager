# RAW 2DD FDD Block Manager (v0.1 / Untested Beta) — ソースビルドマニュアル

本書は、ソースコードから各 OS 向けの配布パッケージ（`dist/*.zip`）を自前でビルドするための手順書です。

> **ビルド済み配布パッケージをご利用の方へ**  
> ビルド済み配布パッケージを利用する場合は、**本書の手順・開発ツールの導入・インターネット接続は一切不要**です。起動方法・初回セキュリティ設定・動かない場合のコマンド・使い方・エラー対策は **[MANUAL.md](./MANUAL.md)** をご覧ください。

---

## 1. 開発・ビルド・OS 動作確認環境

**※ 64-bit OS 専用（32-bit OS 非対応）**

- **MSI EdgeXpert** (Ubuntu 24.04 / arm64)
- **HP ProBook x360 435 G8** (Windows 11 / Ubuntu 24.04 / x64)
- **MacBook Air (M2)** (macOS 15.7.7 / arm64)

---

## 2. 事前準備・インターネット接続およびビルド仕様

- ソースコードからビルドする際の事前準備（開発ツール・依存パッケージの導入）にのみ**インターネット接続が必須**です。**ビルド完了後に生成される配布用 `.zip` の利用時は、事前準備およびインターネット接続は一切不要（オフライン環境）で動作します。**
- 初回の依存パッケージ導入を含めた所要時間の目安は **1〜5分程度** です（導入済みの環境では数十秒程度で完了します）。
- 全 OS ともコンパイルおよびパッケージング作業は専用の一時作業フォルダ（Windows はシステムドライブ直下、Linux / macOS は `/tmp` 配下）上で行われ、**完了時・中断時とも作業用一時ファイルはすべて自動削除**され、`dist/` には完成した配布用 `.zip` のみが出力されます。
- ビルドスクリプト実行中は取得先 URL とコンパイル進捗がターミナル内にリアルタイムで表示され、完了時・エラー時とも **Enter キーを押すまで画面は閉じません**。

---

## 3. Windows (MSYS2 UCRT64) でのビルド手順

1. **ソース ZIP のブロック解除と展開**  
   ダウンロードしたソース `.zip` を右クリック →「プロパティ」を開き、下部にセキュリティ欄の「許可する」がある場合はチェックを入れて「OK」を押してから展開します。

2. **MSYS2 のインストール**（既に導入済みの方は手順 3 へ）  
   公式サイト (https://www.msys2.org/) からインストーラーを入手して導入します。

3. **依存パッケージの導入**（既に導入済みの方は手順 4 へ）  
   スタートメニューから **「MSYS2 UCRT64」** ターミナルを開き、以下を実行します。

       pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-qt6-base mingw-w64-ucrt-x86_64-zlib

4. **ビルド実行**  
   展開したソースフォルダ内の `build_win_x64.bat` をダブルクリックして実行すると、`dist\Raw2DDManager_v0.1_Win_x64_untested_beta.zip` に配布用 ZIP が生成されます。
   - **エラー対策**: システムドライブ直下（`C:\` 等）への一時作業フォルダ作成が権限拒否された場合は、`build_win_x64.bat` を **右クリック →「管理者として実行」** で起動してください。

---

## 4. Linux (x64 / arm64 共通 — Ubuntu 24.04 で確認) でのビルド手順

1. **依存パッケージの導入**（既に導入済みの方は手順 2 へ）  
   端末（Terminal）を開き、以下を実行します。

       sudo apt update && sudo apt install -y build-essential cmake ninja-build qt6-base-dev qt6-base-dev-tools qt6-wayland libgl1-mesa-dev libxcb-cursor0 zlib1g-dev python3

2. **ソースフォルダへの移動とビルド実行**  
   展開したソースフォルダ（`build_linux_x64_arm64.sh` があるフォルダ）をファイルマネージャーで右クリック → **「端末で開く」**（または端末で `cd "<ソースフォルダのフルパス>"` を実行して移動）し、以下の固定コマンドを実行します。

       chmod +x ./build_linux_x64_arm64.sh && ./build_linux_x64_arm64.sh

   アーキテクチャを自動判別し、`dist/Raw2DDManager_v0.1_Linux_x64_untested_beta.zip` または `dist/Raw2DDManager_v0.1_Linux_arm64_untested_beta.zip` に実行権限を保持した配布用 ZIP が生成されます。

---

## 5. macOS (Apple Silicon / arm64) でのビルド手順

1. **Xcode Command Line Tools のインストール**（既に導入済みの方は手順 2 へ）  
   ターミナルを開き、以下を実行します。

       xcode-select --install

   ※`xcode-select: note: Command line tools are already installed...` と表示された場合はすでに導入済み（正常）ですので、そのまま次の手順へ進んでください。

2. **Homebrew 本体のインストール**（既に導入済みの方は手順 3 へ）

       /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
       grep -q '/opt/homebrew/bin/brew' ~/.zprofile 2>/dev/null || echo 'eval "$(/opt/homebrew/bin/brew shellenv)"' >> ~/.zprofile
       eval "$(/opt/homebrew/bin/brew shellenv)"

3. **依存パッケージの導入**（既に導入済みの方は手順 4 へ）

       brew install cmake ninja qtbase

4. **ソースフォルダへの移動とビルド実行**
   - **ソースフォルダへの移動（環境ごとのパス・スペース差の吸収）**: Finder で展開したソースフォルダ（`build_macos_arm64.sh` が入っているフォルダ）を右クリック → **「フォルダに新規ターミナル」** を選ぶか、ターミナルに引用符（`"`）なしで `cd `（`cd` の後ろに半角スペース 1 つ）と入力してから Finder のソースフォルダをターミナルへドラッグ＆ドロップして Enter を押します。
   - **ビルド実行**: 移動後に以下の固定コマンドを実行します。

         chmod +x ./build_macos_arm64.sh && ./build_macos_arm64.sh

   アドホック署名の付与と検証を行った上で、`ditto` によりシンボリックリンク・実行権限・署名を保持した `dist/Raw2DDManager_v0.1_macOS_arm64_untested_beta.zip` が生成されます。
   - **持ち運び・初回起動時の注意**: Windows / Linux / NAS 等を経由して別の Mac へ持ち運ぶ場合は、生成された `.zip` のままコピーし、使用する Mac 上で展開してください。展開後の初回起動手順（`xattr -cr` および「フルディスクアクセス」設定）は **[MANUAL.md](./MANUAL.md)** を参照してください。

---

<a id="english"></a>

---

# RAW 2DD FDD Block Manager (v0.1 / Untested Beta) — Source Build Manual (English)

This manual explains how to compile self-contained release packages (`dist/*.zip`) from source code across Windows, Linux, and macOS.

> **For Users of Pre-Built Release Packages**  
> If you are using a pre-built release package, **none of the steps, toolchains, or internet downloads in this document are needed**. Refer to **[MANUAL.md](./MANUAL.md)** for startup, first-time OS security setup, fallback commands, usage, and troubleshooting.

---

## 1. Build & OS Test Environments

***64-bit OS only (32-bit OS is not supported)***

- **MSI EdgeXpert** (Ubuntu 24.04 / arm64)
- **HP ProBook x360 435 G8** (Windows 11 / Ubuntu 24.04 / x64)
- **MacBook Air (M2)** (macOS 15.7.7 / arm64)

---

## 2. Prerequisites, Internet Connection & Build Behavior

- An internet connection is **required only when installing the build prerequisites below** (toolchains and Qt 6 dependencies). **Running the generated release `.zip` packages requires no prerequisites and no internet connection (offline-ready).**
- Initial setup and compilation typically take **around 1–5 minutes** (under a minute once dependencies are installed).
- Across all 3 OSes, compilation and staging run inside a dedicated temporary workspace (system drive root on Windows, `/tmp` on Linux and macOS); **all temporary build files are automatically deleted upon both completion and abort**, leaving only the finished release `.zip` archive in `dist/`.
- Build scripts display dependency source URLs and real-time compile progress in the terminal, and **wait for the Enter key before closing** on both completion and error.

---

## 3. Windows (MSYS2 UCRT64)

1. **Unblock & Extract Source ZIP**  
   Right-click the downloaded source `.zip` → "Properties"; if "Unblock" is shown at the bottom of the General tab, check it and click "OK" before extracting.

2. **Install MSYS2** (if already installed, skip to Step 3)  
   Download and install MSYS2 from the official website (https://www.msys2.org/).

3. **Install Dependencies** (if already installed, skip to Step 4)  
   Open the **MSYS2 UCRT64** terminal from the Start menu and run:

       pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-qt6-base mingw-w64-ucrt-x86_64-zlib

4. **Run the Build**  
   Run `build_win_x64.bat` inside the extracted source folder to generate `dist\Raw2DDManager_v0.1_Win_x64_untested_beta.zip`.
   - **Troubleshooting**: If Windows denies temporary folder creation at the system drive root (`C:\`), right-click `build_win_x64.bat` and select **"Run as administrator"**.

---

## 4. Linux (x64 / arm64 — Tested on Ubuntu 24.04)

1. **Install Dependencies** (if already installed, skip to Step 2)  
   Open a terminal and run:

       sudo apt update && sudo apt install -y build-essential cmake ninja-build qt6-base-dev qt6-base-dev-tools qt6-wayland libgl1-mesa-dev libxcb-cursor0 zlib1g-dev python3

2. **Move to the Source Folder & Run the Build**  
   Right-click inside the extracted source folder (where `build_linux_x64_arm64.sh` resides) → **"Open in Terminal"** (or run `cd "<Full path to source folder>"`), then run:

       chmod +x ./build_linux_x64_arm64.sh && ./build_linux_x64_arm64.sh

   Automatically detects the architecture and generates `dist/Raw2DDManager_v0.1_Linux_x64_untested_beta.zip` or `dist/Raw2DDManager_v0.1_Linux_arm64_untested_beta.zip` with UNIX execute permissions preserved.

---

## 5. macOS (Apple Silicon / arm64)

1. **Install Xcode Command Line Tools** (if already installed, skip to Step 2)  
   Open Terminal and run:

       xcode-select --install

   * If Terminal prints `xcode-select: note: Command line tools are already installed...`, they are already installed—proceed directly to the next step.

2. **Install Homebrew** (if already installed, skip to Step 3)

       /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
       grep -q '/opt/homebrew/bin/brew' ~/.zprofile 2>/dev/null || echo 'eval "$(/opt/homebrew/bin/brew shellenv)"' >> ~/.zprofile
       eval "$(/opt/homebrew/bin/brew shellenv)"

3. **Install Dependencies** (if already installed, skip to Step 4)

       brew install cmake ninja qtbase

4. **Move to the Source Folder & Run the Build**
   - **Move to Source Folder (Handling Spaces & User Paths)**: In Finder, right-click the extracted source folder (containing `build_macos_arm64.sh`) → **"New Terminal at Folder"**, or type `cd ` (`cd` plus one space, **without** quotes `"`) in Terminal, drag and drop the source folder from Finder into Terminal, and press Enter.
   - **Run the Build**: Run the following fixed command:

         chmod +x ./build_macos_arm64.sh && ./build_macos_arm64.sh

   Applies and verifies ad-hoc signing, then uses `ditto` to generate `dist/Raw2DDManager_v0.1_macOS_arm64_untested_beta.zip` with internal symbolic links, execute permissions, and signatures intact.
   - **Transfer & First-Time Launch**: Copy the generated `.zip` as-is when moving across Windows, Linux, or NAS, and extract it on the target Mac. See **[MANUAL.md](./MANUAL.md)** for first-time launch (`xattr -cr` and Full Disk Access setup).
