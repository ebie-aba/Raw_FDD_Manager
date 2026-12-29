#include "I18nQt.h"
#include "Dialogs.h"
#include "MainWindow.h"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QVBoxLayout>
#include <QFileInfo>
#include <QSettings>
#include <QPlainTextEdit>
#include <QTabWidget>
#include <QAbstractItemView>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QScreen>
#include <QTabBar>
#include <algorithm>

namespace Raw2HDManager {

SlotRestoreOptionDialog::SlotRestoreOptionDialog(QWidget* parent, int file_count, int default_slot, int max_slot,
                                                 const std::string& fixed_mode)
    : QDialog(parent), m_fixedMode(fixed_mode) {
    QString mode_title = (fixed_mode == "OVERWRITE") ? Raw2HDManager::I18n::tr("上書き復元") : Raw2HDManager::I18n::tr("挿入復元");
    setWindowTitle(Raw2HDManager::I18nQt::trQ("個別・複数ファイル復元（%1）の配置先指定").arg(mode_title));
    setMinimumWidth(360);

    auto* layout = new QVBoxLayout(this);

    QString mode_desc = (fixed_mode == "OVERWRITE")
        ? Raw2HDManager::I18n::tr("指定した配置先スロットを基準に、選択ファイル数分を順に上書き配置します。")
        : Raw2HDManager::I18n::tr("指定した配置先スロットを基準に、選択ファイル数分を挿入します（後方に既存データがある場合はスライド確認を行います）。");

    auto* info = new QLabel(
        Raw2HDManager::I18nQt::trQ("配置方式: %1 ／ 選択ファイル数: %2 件\n%3\n※ファイル名に含まれるスロット番号には依存せず、ここで指定した配置先スロットを基準に配置します。")
            .arg(mode_title)
            .arg(file_count)
            .arg(mode_desc),
        this
    );
    info->setWordWrap(true);
    layout->addWidget(info);

    auto* form = new QFormLayout();
    m_spinStartSlot = new QSpinBox(this);
    int upper = std::max(0, max_slot - 1);
    m_spinStartSlot->setRange(0, upper);
    m_spinStartSlot->setValue(std::max(0, std::min(default_slot, upper)));
    form->addRow(Raw2HDManager::I18n::tr("配置先開始スロット番号 (000〜999):"), m_spinStartSlot);
    layout->addLayout(form);

    auto* btn_layout = new QHBoxLayout();
    btn_layout->addStretch();
    auto* btn_ok = new QPushButton("OK", this);
    auto* btn_cancel = new QPushButton(Raw2HDManager::I18n::tr("中止"), this);
    btn_ok->setStyleSheet("font-weight: bold;");
    btn_cancel->setStyleSheet("font-weight: bold;");
    connect(btn_ok, &QPushButton::clicked, this, &QDialog::accept);
    connect(btn_cancel, &QPushButton::clicked, this, &QDialog::reject);
    btn_layout->addWidget(btn_ok);
    btn_layout->addWidget(btn_cancel);
    layout->addLayout(btn_layout);
}

std::pair<int, std::string> SlotRestoreOptionDialog::getValues() const {
    return {m_spinStartSlot->value(), m_fixedMode};
}

BatchCloneContinueDialog::BatchCloneContinueDialog(MainWindow* parent, int completed_count, bool ejected_ok)
    : QDialog(parent), m_mainWindow(parent), m_actionResult("FINISH") {
    setWindowTitle(Raw2HDManager::I18nQt::trQ("大量複製 - 連続複製確認（完了本数: %1 本）").arg(completed_count));
    setMinimumWidth(400);

    auto* layout = new QVBoxLayout(this);

    QString body_text = ejected_ok
        ? Raw2HDManager::I18nQt::trQ("%1 本目の複製書き込みと安全な取り外しが完了しました。そのままUSBを抜くことができます。\n続ける場合は、完了したUSBを抜いて次のコピー先USBを接続し、「🔄 USB検索更新」を押してからコピー先を選択してください。\n※「終了」を押すと保持している複製用メモリを解放して終了します。").arg(completed_count)
#if defined(_WIN32)
        : Raw2HDManager::I18nQt::trQ("%1 本目の複製書き込み（データ同期）は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nエクスプローラー等を閉じてから、OS側の「ハードウェアの安全な取り外し」を行ってUSBを抜いてください。\n続ける場合は、次のコピー先USBを接続し、「🔄 USB検索更新」を押してからコピー先を選択してください。\n※「終了」を押すと保持している複製用メモリを解放して終了します。").arg(completed_count);
#elif defined(__APPLE__)
        : Raw2HDManager::I18nQt::trQ("%1 本目の複製書き込み（データ同期）は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nFinder や他アプリを閉じてから、Finder またはディスクユーティリティの「取り出し」を行ってUSBを抜いてください。\n続ける場合は、次のコピー先USBを接続し、「🔄 USB検索更新」を押してからコピー先を選択してください。\n※「終了」を押すと保持している複製用メモリを解放して終了します。").arg(completed_count);
#else
        : Raw2HDManager::I18nQt::trQ("%1 本目の複製書き込み（データ同期）は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nファイルマネージャーや端末等を閉じてから、デスクトップ環境側の「安全に取り外す（アンマウント）」を行ってUSBを抜いてください。\n続ける場合は、次のコピー先USBを接続し、「🔄 USB検索更新」を押してからコピー先を選択してください。\n※「終了」を押すと保持している複製用メモリを解放して終了します。").arg(completed_count);
#endif

    auto* msg = new QLabel(body_text, this);
    msg->setWordWrap(true);
    layout->addWidget(msg);

    auto* row_usb = new QHBoxLayout();
    row_usb->addWidget(new QLabel(Raw2HDManager::I18n::tr("次のコピー先USB:"), this));
    m_comboNextDrive = new QComboBox(this);
    m_comboNextDrive->setMinimumWidth(140);
    m_comboNextDrive->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_comboNextDrive->setMinimumContentsLength(16);
    if (m_comboNextDrive->view()) {
        m_comboNextDrive->view()->setTextElideMode(Qt::ElideNone);
        m_comboNextDrive->view()->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    }
    row_usb->addWidget(m_comboNextDrive, 1);

    m_btnRefresh = new QPushButton(Raw2HDManager::I18n::tr("🔄 USB検索更新"), this);
    m_btnRefresh->setStyleSheet("font-weight: bold;");
    connect(m_btnRefresh, &QPushButton::clicked, this, &BatchCloneContinueDialog::onRefreshDrivesClicked);
    row_usb->addWidget(m_btnRefresh);
    layout->addLayout(row_usb);

    auto* btn_row = new QHBoxLayout();
    btn_row->addStretch();

    m_btnNext = new QPushButton(Raw2HDManager::I18n::tr("▶️ 次のUSBへ複製実行"), this);
    m_btnNext->setStyleSheet("font-weight: bold; background-color: #2b78e4; color: white; padding: 6px 14px;");
    connect(m_btnNext, &QPushButton::clicked, this, &BatchCloneContinueDialog::onNextClicked);

    m_btnFinish = new QPushButton(Raw2HDManager::I18n::tr("⏹️ 終了（メモリ解放）"), this);
    m_btnFinish->setStyleSheet("font-weight: bold; padding: 6px 14px;");
    connect(m_btnFinish, &QPushButton::clicked, this, &BatchCloneContinueDialog::onFinishClicked);

    btn_row->addWidget(m_btnNext);
    btn_row->addWidget(m_btnFinish);
    layout->addLayout(btn_row);

    if (m_mainWindow) {
        m_mainWindow->updateDriveList(false);
    }
    populateFromMain();
}

void BatchCloneContinueDialog::populateFromMain() {
    m_comboNextDrive->clear();
    if (m_mainWindow && m_mainWindow->combo_drives) {
        for (int i = 0; i < m_mainWindow->combo_drives->count(); ++i) {
            m_comboNextDrive->addItem(
                m_mainWindow->combo_drives->itemText(i),
                m_mainWindow->combo_drives->itemData(i)
            );
        }
    }
    m_btnNext->setEnabled(m_comboNextDrive->count() > 0);
    if (m_comboNextDrive && m_comboNextDrive->view()) {
        const QFontMetrics fm(m_comboNextDrive->font());
        int max_w = 0;
        for (int i = 0; i < m_comboNextDrive->count(); ++i) {
            max_w = std::max(max_w, fm.horizontalAdvance(m_comboNextDrive->itemText(i)));
        }
        if (max_w > 0) {
            m_comboNextDrive->view()->setMinimumWidth(max_w + 40);
        }
    }
}

void BatchCloneContinueDialog::onRefreshDrivesClicked() {
    if (m_mainWindow) {
        m_mainWindow->updateDriveList(true);
    }
    populateFromMain();
}

void BatchCloneContinueDialog::onNextClicked() {
    std::string dev_id = m_comboNextDrive->currentData().toString().toStdString();
    if (dev_id.empty()) {
        QMessageBox::warning(this, Raw2HDManager::I18n::tr("未選択"), Raw2HDManager::I18n::tr("次のコピー先USBドライブを選択してください。"));
        return;
    }
    m_selectedTargetDrive = dev_id;
    m_actionResult = "NEXT";
    accept();
}

void BatchCloneContinueDialog::onFinishClicked() {
    m_actionResult = "FINISH";
    reject();
}


TermsOfUseDialog::TermsOfUseDialog(QWidget* parent, bool require_agreement)
    : QDialog(parent) {
    setWindowTitle(Raw2HDManager::I18n::tr("利用規約等"));

    QScreen* scr = parent ? parent->screen() : nullptr;
    if (!scr) scr = QGuiApplication::primaryScreen();
    const QRect avail = (scr && scr->availableGeometry().isValid())
                            ? scr->availableGeometry()
                            : QRect(0, 0, 1280, 800);
    const int max_dlg_w = std::max(420, avail.width() - 28);
    const int max_dlg_h = std::max(280, avail.height() - 48);
    setMinimumSize(std::min(500, max_dlg_w), std::min(320, max_dlg_h));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);

    auto* tab_widget = new QTabWidget(this);
    tab_widget->setUsesScrollButtons(true);
    if (tab_widget->tabBar()) {
        tab_widget->tabBar()->setElideMode(Qt::ElideNone);
    }

    auto* philosophy_edit = new QPlainTextEdit(tab_widget);
    philosophy_edit->setReadOnly(true);
    philosophy_edit->setPlainText(Raw2HDManager::I18nQt::trQ("【基本理念・開発方針】\n\n1. 安価で透明性の高いオープンな保守ツール\n本ソフトウェアは、レガシー機器の維持・延命に向けた安価で透明性の高い保守手段を提供することを目的に開発しました。\n市販のUSB-FDDエミュレーターの純正ファームウェアをそのまま活用する前提とし、中身が不透明な独自ツールや特定環境への依存を避ける方針をとっています。\n\n2. 現場での実機検証・カスタムの土台（ベース実装）\n本ソフトウェアは、そのまま実運用に供するだけでなく、現場での実機検証や独自カスタマイズを行うための「ベース実装（土台）」としてソースコードを公開しています。特殊な独自仕様や過剰な依存を避け、標準的な構造で実装しています。\nなお、本ソフトウェアのコード作成にはAIを補助として利用しています。\n\n3. オープンな利用と継続性\n本ソフトウェアの利用・改変・組み込み・再配布にあたり、事前連絡・利用申請・利用料は一切不要です。\nまた、利用状況の報告や不具合・改修内容のフィードバックも義務付けず、要請もしません。現場の機密情報保持やクローズド環境での運用を最優先していただけます（その代わり、作者側からの個別サポートも原則として行いません）。\n特定の企業や業者による囲い込みを防ぎ、誰もが低コストでレガシー機器の保守を継続できる環境を残すことを目指しています。\n\n配布元 URL（GitHub）: https://github.com/ebie-aba/Raw_FDD_Manager\n\n4. カンパウェア・開発支援（任意）\n本ソフトウェアはカンパウェア（任意寄付制）です。維持管理や実機検証の活動を支援いただける場合は、以下より任意のカンパをお受けしております。なお、カンパの有無にかかわらず利用規約上の条件（無保証・サポート対象外等）は一切変わりません。\n支援窓口（PayPal.Me）: https://paypal.me/ebieaba"));
    tab_widget->addTab(philosophy_edit, Raw2HDManager::I18n::tr("基本理念"));

    auto* terms_edit = new QPlainTextEdit(tab_widget);
    terms_edit->setReadOnly(true);
#if defined(_WIN32)
    terms_edit->setPlainText(Raw2HDManager::I18nQt::trQ("【利用規約・免責事項（RAW 2HD FDD Block Manager）】\nCopyright (c) 2026 EbieAba\n\n1. 目的と利用範囲\n本ソフトウェアは、レガシー機器の維持・延命に向けた安価な保守手段を提供することを目的としています。以下の利用はすべて自由です。\n・個人利用、および自組織（自社・自施設等）の設備・機材の保守目的での利用\n・学校・教育機関（学校教育法等に定める学校・専修学校、および公共職業能力開発施設）における授業・実習・研究・機材保守・資料保全での利用\n・公的機関（国・地方公共団体、およびこれらが設置する公設試験研究機関・公立の図書館・博物館・資料館等。国立・公立の大学・高専・博物館等の独立行政法人を含む）における公的業務・研究・技術支援・資料保全での利用\n※社団法人・財団法人（公益法人を含む）・特殊法人・権利管理団体・業界団体等の民間法人および各種団体は、上記の「公的機関」「学校・教育機関」には一切含みません。\n\n2. 金銭授受の発生する業務・有償保守等での利用条件\n金銭授受の発生する業務において、顧客および第三者の機材・データに対して本ソフトウェアを使用する場合（※第1項に定める学校・教育機関および公的機関の本来の教育・公的業務を除く）は、ソースコードの構造を自ら理解し、トラブル対応・保守・機能改修まで自力で全責任を負える技術力・体制を持つことを必須条件とします。無償公開である本ツールの丸投げや本ツールをそのまま使用すること、付加価値のない単体転売、その他他者の成果物にただ乗りする形での不当な営利行為は固く禁止します。\n\n3. 改変・再配布\nソースコードを基にした改変・独自システムへの組み込み・再配布は自由です。ただし、大元のソースとして著作権表記および配布元 URL（GitHub）を必ず明記してください。\n著作権表記: Copyright (c) 2026 EbieAba\n配布元 URL: https://github.com/ebie-aba/Raw_FDD_Manager\n\n4. 無保証・免責・サポート方針\n本ソフトウェアは現状のまま提供されます。物理ドライブの初期化・直接書き込みを行う性質上、本ソフトウェアの使用により生じたデータ消失・機器破損その他一切の損害について作者は責任を負いません。任意の支援の有無にかかわらず、個別サポート、不具合修正、およびアップデートは原則として行いません。\n\n5. 商標・権利表記\n記載されている会社名・製品名・規格名は各社の商標または登録商標です。本ソフトウェアは非公式の独立したツールです。\n\n6. 使用ライブラリ・ライセンス表記\n本ソフトウェアは以下のオープンソースソフトウェアを使用しています。各ライブラリのライセンス条件はそれぞれのライセンス条文に従います。\n・Qt 6（LGPL v3 / 動的リンク — Copyright (C) The Qt Company Ltd. and other contributors）\n・zlib（zlib License）\n・MinGW-w64 / GCC ランタイム（Windows 版・GCC Runtime Library Exception）\n※バイナリ配布物に含まれる依存ライブラリの詳細は、同梱のライセンス文書（licenses/LICENSE.LGPLv3.txt、licenses/LICENSE.GPLv3.txt、licenses/THIRD_PARTY_LICENSES.txt）を参照してください。"));
#else
    terms_edit->setPlainText(Raw2HDManager::I18nQt::trQ("【利用規約・免責事項（RAW 2HD FDD Block Manager）】\nCopyright (c) 2026 EbieAba\n\n1. 目的と利用範囲\n本ソフトウェアは、レガシー機器の維持・延命に向けた安価な保守手段を提供することを目的としています。以下の利用はすべて自由です。\n・個人利用、および自組織（自社・自施設等）の設備・機材の保守目的での利用\n・学校・教育機関（学校教育法等に定める学校・専修学校、および公共職業能力開発施設）における授業・実習・研究・機材保守・資料保全での利用\n・公的機関（国・地方公共団体、およびこれらが設置する公設試験研究機関・公立の図書館・博物館・資料館等。国立・公立の大学・高専・博物館等の独立行政法人を含む）における公的業務・研究・技術支援・資料保全での利用\n※社団法人・財団法人（公益法人を含む）・特殊法人・権利管理団体・業界団体等の民間法人および各種団体は、上記の「公的機関」「学校・教育機関」には一切含みません。\n\n2. 金銭授受の発生する業務・有償保守等での利用条件\n金銭授受の発生する業務において、顧客および第三者の機材・データに対して本ソフトウェアを使用する場合（※第1項に定める学校・教育機関および公的機関の本来の教育・公的業務を除く）は、ソースコードの構造を自ら理解し、トラブル対応・保守・機能改修まで自力で全責任を負える技術力・体制を持つことを必須条件とします。無償公開である本ツールの丸投げや本ツールをそのまま使用すること、付加価値のない単体転売、その他他者の成果物にただ乗りする形での不当な営利行為は固く禁止します。\n\n3. 改変・再配布\nソースコードを基にした改変・独自システムへの組み込み・再配布は自由です。ただし、大元のソースとして著作権表記および配布元 URL（GitHub）を必ず明記してください。\n著作権表記: Copyright (c) 2026 EbieAba\n配布元 URL: https://github.com/ebie-aba/Raw_FDD_Manager\n\n4. 無保証・免責・サポート方針\n本ソフトウェアは現状のまま提供されます。物理ドライブの初期化・直接書き込みを行う性質上、本ソフトウェアの使用により生じたデータ消失・機器破損その他一切の損害について作者は責任を負いません。任意の支援の有無にかかわらず、個別サポート、不具合修正、およびアップデートは原則として行いません。\n\n5. 商標・権利表記\n記載されている会社名・製品名・規格名は各社の商標または登録商標です。本ソフトウェアは非公式の独立したツールです。\n\n6. 使用ライブラリ・ライセンス表記\n本ソフトウェアは以下のオープンソースソフトウェアを使用しています。各ライブラリのライセンス条件はそれぞれのライセンス条文に従います。\n・Qt 6（LGPL v3 / 動的リンク — Copyright (C) The Qt Company Ltd. and other contributors）\n・zlib（zlib License）\n※バイナリ配布物に含まれる依存ライブラリの詳細は、同梱のライセンス文書（licenses/LICENSE.LGPLv3.txt、licenses/LICENSE.GPLv3.txt、licenses/THIRD_PARTY_LICENSES.txt）を参照してください。"));
#endif
    tab_widget->addTab(terms_edit, Raw2HDManager::I18n::tr("利用規約・ライセンス"));

    tab_widget->setCurrentIndex(require_agreement ? 1 : 0);
    layout->addWidget(tab_widget, 1);

    auto* btn_row = new QHBoxLayout();
    btn_row->addStretch();

    if (require_agreement) {
        auto* btn_agree = new QPushButton(Raw2HDManager::I18n::tr("✅ 同意して開始"), this);
        btn_agree->setStyleSheet("font-weight: bold; background-color: #2b78e4; color: white; padding: 6px 16px;");
        connect(btn_agree, &QPushButton::clicked, this, &QDialog::accept);

        auto* btn_exit = new QPushButton(Raw2HDManager::I18n::tr("終了"), this);
        btn_exit->setStyleSheet("font-weight: bold; padding: 6px 16px;");
        connect(btn_exit, &QPushButton::clicked, this, &QDialog::reject);

        btn_row->addWidget(btn_agree);
        btn_row->addWidget(btn_exit);
    } else {
        auto* btn_close = new QPushButton(Raw2HDManager::I18n::tr("閉じる"), this);
        btn_close->setStyleSheet("font-weight: bold; padding: 6px 16px;");
        connect(btn_close, &QPushButton::clicked, this, &QDialog::accept);
        btn_row->addWidget(btn_close);
    }

    layout->addLayout(btn_row);

    const QFontMetrics fm(this->font());
    const int ideal_w = std::clamp(fm.averageCharWidth() * 76 + 64, minimumWidth(), std::min(960, max_dlg_w));
    const int ideal_h = std::clamp(fm.height() * 26 + 110, minimumHeight(), std::min(720, max_dlg_h));
    resize(ideal_w, ideal_h);
}

bool TermsOfUseDialog::ensureAcceptedOnStartup(QWidget* parent) {
    if (I18nQt::sessionTermsAccepted()) {
        return true;
    }
    const QString ini_path = I18nQt::portableSettingsPath();
    if (I18nQt::canReadPortableSettings()) {
        QSettings settings(ini_path, QSettings::IniFormat);
        if (settings.value("ui/terms_accepted_v1", false).toBool()) {
            I18nQt::setSessionTermsAccepted(true);
            return true;
        }
    }
    TermsOfUseDialog dlg(parent, true);
    if (dlg.exec() == QDialog::Accepted) {
        I18nQt::setSessionTermsAccepted(true);
        if (I18nQt::canWritePortableSettings()) {
            QSettings settings(ini_path, QSettings::IniFormat);
            settings.setValue("ui/terms_accepted_v1", true);
            I18nQt::syncPortableSettings(settings, parent);
        } else {
            I18nQt::notifyReadOnlyPortableOnce(parent);
        }
        return true;
    }
    return false;
}

} // namespace Raw2HDManager
