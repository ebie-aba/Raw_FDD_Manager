# RAW 2DD FDD Block Manager (v0.1 / Untested Beta)

ファームウェア書き換え不要。市販の 2DD 向け USB-FDD エミュレーター（1MB 境界・RAW ブロック方式／3桁 LED 型）の性能を引き出すためのクロスプラットフォーム PC 管理ツールです（**実機未検証ベータ版**）。

> **ドキュメント案内（ご利用前に必ずお読みください）**
> - **起動方法・初回セキュリティ設定・動かない場合のコマンド・対応機種・使い方・エラー対策**  
>   **[MANUAL.md](./MANUAL.md)** をご覧ください。
> - **ソースコードからのビルド手順・開発／動作確認環境**  
>   ソースパッケージおよび GitHub リポジトリ内の **BUILD_MANUAL.md** をご覧ください（※ビルド済み配布パッケージの利用時は不要です）。

---

## 配布パッケージ案内

以下の Releases ページより、お使いの環境に合った配布パッケージをダウンロードして展開してください（インストール不要）。

- ダウンロード先 URL（GitHub Releases）: https://github.com/ebie-aba/Raw_FDD_Manager/releases

**ビルド後のパッケージ（ビルド済み配布パッケージを含む）の利用時は、事前準備（開発ツールやライブラリのインストール）およびインターネット接続は一切不要（オフライン環境・クローズド環境）で動作します。**
設定ファイルはアプリフォルダ直下の `Raw2DDManager.ini`（macOS は `.app` と同一フォルダ）に保存されます。

| パッケージ名 | 対象環境 | 起動ファイル |
| :--- | :--- | :--- |
| `Raw2DDManager_v0.1_Win_x64_untested_beta` | Windows (x64 — Windows 11 で確認) | `Raw2DDManager.exe` |
| `Raw2DDManager_v0.1_Linux_x64_untested_beta` | Linux (x64 — Ubuntu 24.04 で確認) | `run_raw2dd_manager.sh` |
| `Raw2DDManager_v0.1_Linux_arm64_untested_beta` | Linux (arm64 — Ubuntu 24.04 で確認) | `run_raw2dd_manager.sh` |
| `Raw2DDManager_v0.1_macOS_arm64_untested_beta` | macOS (arm64: Apple Silicon — macOS 15.7.7 で確認) | `Raw2DDManager.app` |

- 各 OS での初回起動手順（Windows の ZIP ブロック解除、macOS の Gatekeeper 解除および「フルディスクアクセス」許可）、通常起動で動かない場合の代替コマンド、およびエラー対策はすべて **[MANUAL.md](./MANUAL.md)** に記載しています。
- ビルド環境より古い OS 向けにソースコードから自前でビルドする場合は、ソースパッケージまたは GitHub リポジトリ内の **BUILD_MANUAL.md** を参照してください。

---

## 動作環境

**※ 64-bit OS 専用（32-bit OS 非対応）**

| OS | 対応アーキテクチャ | 備考 |
| :--- | :--- | :--- |
| **Windows** | x64 | Windows 11 で確認 |
| **Linux** | x64 / arm64 | Ubuntu 24.04 で確認 |
| **macOS** | arm64 (Apple Silicon) | macOS 15.7.7 で確認 |

### メモリ要件（空きメモリ目安）
- **最低動作環境（100枚目安）：** 空きメモリ **1 GB 以上**
- **推奨動作環境（1,000枚目安）：** 空きメモリ **4 GB 以上**（搭載メモリ **8 GB 以上**推奨）

※ 搭載メモリ 4 GB の環境では、OS 側の消費メモリにより 1,000 枚規模の読み込みが困難になる場合があります。  
※ フル書き込みされた 1,000 枚すべてを同梱した状態での動作は未検証です。

---

## ライセンス・利用規約（RAW 2DD FDD Block Manager）

詳細はリポジトリ直下の `LICENSE` および `licenses/THIRD_PARTY_LICENSES.txt` を参照してください。

**Copyright (c) 2026 EbieAba**

1. **目的と利用範囲**  
   本ソフトウェアは、レガシー機器の維持・延命に向けた安価な保守手段を提供することを目的としています。以下の利用はすべて自由です。
   - 個人利用、および自組織（自社・自施設等）の設備・機材の保守目的での利用
   - **学校・教育機関**（学校教育法等に定める学校・専修学校、および公共職業能力開発施設）における授業・実習・研究・機材保守・資料保全での利用
   - **公的機関**（国・地方公共団体、およびこれらが設置する公設試験研究機関・公立の図書館・博物館・資料館等。国立・公立の大学・高専・博物館等の独立行政法人を含む）における公的業務・研究・技術支援・資料保全での利用

   ※社団法人・財団法人（公益法人を含む）・特殊法人・権利管理団体・業界団体等の民間法人および各種団体は、上記の「公的機関」「学校・教育機関」には一切含みません。

2. **金銭授受の発生する業務・有償保守等での利用条件**  
   金銭授受の発生する業務において、顧客および第三者の機材・データに対して本ソフトウェアを使用する場合（※第1項に定める学校・教育機関および公的機関の本来の教育・公的業務を除く）は、ソースコードの構造を自ら理解し、トラブル対応・保守・機能改修まで自力で全責任を負える技術力・体制を持つことを必須条件とします。無償公開である本ツールの丸投げや本ツールをそのまま使用すること、付加価値のない単体転売、その他他者の成果物にただ乗りする形での不当な営利行為は固く禁止します。

3. **改変・再配布**  
   ソースコードを基にした改変・独自システムへの組み込み・再配布は自由です。ただし、大元のソースとして著作権表記および配布元 URL（GitHub）を必ず明記してください。  
   著作権表記: Copyright (c) 2026 EbieAba  
   配布元 URL: https://github.com/ebie-aba/Raw_FDD_Manager

4. **無保証・免責・サポート方針**  
   本ソフトウェアは現状のまま提供されます。物理ドライブの初期化・直接書き込みを行う性質上、本ソフトウェアの使用により生じたデータ消失・機器破損その他一切の損害について作者は責任を負いません。任意の支援の有無にかかわらず、個別サポート、不具合修正、およびアップデートは原則として行いません。

5. **商標・権利表記**  
   記載されている会社名・製品名・規格名は各社の商標または登録商標です。本ソフトウェアは非公式の独立したツールです。

6. **使用ライブラリ・ライセンス表記**  
   本ソフトウェアは以下のオープンソースソフトウェアを使用しています。各ライブラリのライセンス条件はそれぞれのライセンス条文に従います。
   - Qt 6（LGPL v3 / 動的リンク — Copyright (C) The Qt Company Ltd. and other contributors）
   - zlib（zlib License）
   - MinGW-w64 / GCC ランタイム（Windows 版・GCC Runtime Library Exception）

   ※バイナリ配布物に含まれる依存ライブラリの詳細は、同梱のライセンス文書（licenses/LICENSE.LGPLv3.txt、licenses/LICENSE.GPLv3.txt、licenses/THIRD_PARTY_LICENSES.txt）を参照してください。

---

## 基本理念・開発方針

1. **安価で透明性の高いオープンな保守ツール**  
   本ソフトウェアは、レガシー機器の維持・延命に向けた安価で透明性の高い保守手段を提供することを目的に開発しました。  
   市販の USB-FDD エミュレーターの純正ファームウェアをそのまま活用する前提とし、中身が不透明な独自ツールや特定環境への依存を避ける方針をとっています。

2. **現場での実機検証・カスタムの土台（ベース実装）**  
   本ソフトウェアは、そのまま実運用に供するだけでなく、現場での実機検証や独自カスタマイズを行うための「ベース実装（土台）」としてソースコードを公開しています。特殊な独自仕様や過剰な依存を避け、標準的な構造で実装しています。  
   なお、本ソフトウェアのコード作成には AI を補助として利用しています。

3. **オープンな利用と継続性**  
   本ソフトウェアの利用・改変・組み込み・再配布にあたり、事前連絡・利用申請・利用料は一切不要です。  
   また、利用状況の報告や不具合・改修内容のフィードバックも義務付けず、要請もしません。現場の機密情報保持やクローズド環境での運用を最優先していただけます（その代わり、作者側からの個別サポートも原則として行いません）。  
   特定の企業や業者による囲い込みを防ぎ、誰もが低コストでレガシー機器の保守を継続できる環境を残すことを目指しています。

   - 配布元 URL（GitHub）: https://github.com/ebie-aba/Raw_FDD_Manager

4. **カンパウェア・開発支援（任意）**  
   本ソフトウェアはカンパウェア（任意寄付制）です。維持管理や実機検証の活動を支援いただける場合は、以下より任意のカンパをお受けしております。なお、カンパの有無にかかわらず利用規約上の条件（無保証・サポート対象外等）は一切変わりません。

   - 支援窓口（PayPal.Me）: https://paypal.me/ebieaba

---

<a id="english"></a>

---

# RAW 2DD FDD Block Manager (v0.1 / Untested Beta) — English

No firmware flashing required — a cross-platform PC management utility designed to unlock the potential of off-the-shelf 2DD USB-FDD emulators (1MB-stride RAW block-based / 3-digit LED) (**untested beta on physical hardware**).

> **Documentation Guide (Please Read Before Use)**
> - **Startup Guide, First-Time OS Security Setup, Fallback Launch Commands, Supported Hardware, Usage & Troubleshooting**  
>   Read **[MANUAL.md](./MANUAL.md)**.
> - **Building from Source & Test Environments**  
>   See **BUILD_MANUAL.md** in the source package or GitHub repository (not needed when using pre-built release packages).

---

## Release Packages

Download and extract the release package for your platform from the Releases page (no installation required):

- Download URL (GitHub Releases): https://github.com/ebie-aba/Raw_FDD_Manager/releases

**No prerequisites (no installation of development tools or libraries) and no internet connection are required when running packaged builds (including both pre-built release packages and self-built packages)**—fully functional in offline and air-gapped environments. UI settings are stored in `Raw2DDManager.ini` inside the application directory (next to `Raw2DDManager.app` on macOS).

| Package | Target Platform | Entry Point |
| :--- | :--- | :--- |
| `Raw2DDManager_v0.1_Win_x64_untested_beta` | Windows (x64 — Tested on Windows 11) | `Raw2DDManager.exe` |
| `Raw2DDManager_v0.1_Linux_x64_untested_beta` | Linux (x64 — Tested on Ubuntu 24.04) | `run_raw2dd_manager.sh` |
| `Raw2DDManager_v0.1_Linux_arm64_untested_beta` | Linux (arm64 — Tested on Ubuntu 24.04) | `run_raw2dd_manager.sh` |
| `Raw2DDManager_v0.1_macOS_arm64_untested_beta` | macOS (arm64: Apple Silicon — Tested on macOS 15.7.7) | `Raw2DDManager.app` |

- First-time OS security steps (unblocking Windows `.zip` files, macOS Gatekeeper & Full Disk Access setup), fallback terminal launch commands, and troubleshooting are all documented in **[MANUAL.md](./MANUAL.md)**.
- To build from source (for example, to target an older OS version), see **BUILD_MANUAL.md** in the source package or GitHub repository.

---

## System Requirements

***64-bit OS only (32-bit OS is not supported)***

| OS | Architecture | Notes |
| :--- | :--- | :--- |
| **Windows** | x64 | Tested on Windows 11 |
| **Linux** | x64 / arm64 | Tested on Ubuntu 24.04 |
| **macOS** | arm64 (Apple Silicon) | Tested on macOS 15.7.7 |

### Memory Requirements (Available RAM)
- **Minimum (approx. 100 disks):** **1 GB or more** of available RAM
- **Recommended (approx. 1,000 disks):** **4 GB or more** of available RAM (**8 GB+** total system RAM recommended)

*Note: On systems with 4 GB of total RAM, loading 1,000 slots may fail due to OS memory usage.*  
*Note: Operation with a full set of 1,000 fully written disk images bundled together has not been verified.*

---

## License & Terms (RAW 2DD FDD Block Manager)

See `LICENSE` and `licenses/THIRD_PARTY_LICENSES.txt` for full details.

**Copyright (c) 2026 EbieAba**

1. **Purpose & Permitted Use**  
   This software is provided as an affordable maintenance tool for preserving legacy hardware. Use is free under all of the following categories:
   - Personal use, and use for maintaining your own organization's (company's or facility's) internal equipment
   - **Schools & Educational Institutions** (statutorily accredited schools, specialized training colleges, and public vocational training facilities) for classes, hands-on training, academic research, equipment maintenance, and archival preservation
   - **Government & Public Institutions** (national and local governments, public testing/research institutes, public libraries, museums, and archives established by them, including national/public universities, technical colleges, and museum independent administrative institutions) for official public duties, research, technical support, and archival preservation
   * Private legal entities and organizations—including general or public-interest incorporated associations and foundations, quasi-governmental/special corporations, copyright/rights-management organizations (collecting societies), and industry/trade associations—are strictly excluded from "Government & Public Institutions" and "Schools & Educational Institutions" above.

2. **Conditions for Paid / Commercial Use**  
   When using this software in any paid or commercial work involving customers' or third parties' equipment or data (excluding the official educational and public duties of the schools, educational institutions, and public institutions defined in Section 1), you MUST have the technical capability to understand the source code and take full independent responsibility for troubleshooting, maintenance, and modification. Free-riding on this free tool—including unassisted pass-through use, using this tool as-is without independent modification or added value, standalone resale, or any other unfair commercial exploitation—is strictly prohibited.

3. **Modification & Redistribution**  
   Modification, integration into your own systems, and redistribution based on the source code are permitted, provided that the original copyright notice and source URL (GitHub) are clearly retained and credited.  
   Copyright: Copyright (c) 2026 EbieAba  
   Source URL: https://github.com/ebie-aba/Raw_FDD_Manager

4. **Disclaimer & Support Policy**  
   This software is provided "AS IS" without warranty of any kind. Because it performs raw physical drive wiping and direct sector writes, the author assumes no liability for any data loss, hardware damage, or other damages. Regardless of any voluntary support, no individual support, bug fixes, or updates are provided.

5. **Trademarks**  
   All company, product, and format names are trademarks or registered trademarks of their respective owners. This is an unofficial, independent tool.

6. **Third-Party Libraries & Licenses**  
   This software uses the following open-source libraries, each governed by its respective license:
   - Qt 6 (LGPL v3 / dynamically linked — Copyright (C) The Qt Company Ltd. and other contributors)
   - zlib (zlib License)
   - MinGW-w64 / GCC Runtime (Windows build / GCC Runtime Library Exception)
   * For details on dependent libraries bundled with binary distributions, please refer to the included license documents (licenses/LICENSE.LGPLv3.txt, licenses/LICENSE.GPLv3.txt, licenses/THIRD_PARTY_LICENSES.txt).

---

## Philosophy & Design Policy

1. **Affordable, Transparent, Open Maintenance Tool**  
   This software was developed to provide an affordable and transparent maintenance solution for preserving legacy equipment. It is designed to work with stock firmware on off-the-shelf USB-FDD emulators, avoiding reliance on opaque proprietary utilities or locked-in environments.
2. **A Base Implementation for Field Verification & Customization**  
   In addition to practical day-to-day use, the source code is published as a clean "base implementation" for field hardware verification and custom adaptation, built with standard, straightforward code without unnecessary dependencies.  
   Note: AI tools were used to assist in writing the source code.
3. **Open Access & Continuity**  
   No prior contact, permission, or license fee is required to use, modify, integrate, or redistribute this software. Feedback, usage reports, or sharing of modifications are neither required nor requested, allowing you to prioritize confidentiality and closed-network operation (in turn, no individual support is provided by the author).
   - Source URL (GitHub): https://github.com/ebie-aba/Raw_FDD_Manager
4. **Donationware & Voluntary Support (Optional)**  
   This software is distributed as donationware. Voluntary donations are appreciated via PayPal.Me and do not alter any Terms of Use conditions (no warranty, no individual support, etc.).
   - Donation Link (PayPal.Me): https://paypal.me/ebieaba
