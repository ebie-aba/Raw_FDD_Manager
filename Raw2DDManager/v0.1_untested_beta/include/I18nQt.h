#ifndef I18N_QT_H
#define I18N_QT_H

#include "I18n.h"

#include <QSettings>
#include <QString>
#include <QWidget>

namespace Raw2DDManager {

class I18nQt {
public:
    static QString portableSettingsPath();
    static bool isMacAppTranslocated();
    static bool canReadPortableSettings();
    static bool isHostDirectoryWritableZeroTrace(const QString& dir_qpath);
    static bool canWritePortableSettings();
    static void notifyReadOnlyPortableOnce(QWidget* parent = nullptr);
    static bool sessionTermsAccepted();
    static void setSessionTermsAccepted(bool accepted);

    static void syncPortableSettings(QSettings& settings, QWidget* notify_parent = nullptr);

    static void initFromSettings();
    static void saveToSettings(QWidget* notify_parent = nullptr);
    static QString trQ(const char* jp_text);
    static QString translateQ(const QString& jp_text);

    static void captureJapaneseOriginals(QWidget* root);
    static void retranslateWidgetTree(QWidget* root);
};

} // namespace Raw2DDManager

#endif // I18N_QT_H
