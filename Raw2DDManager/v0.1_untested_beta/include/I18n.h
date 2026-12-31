#ifndef I18N_H
#define I18N_H

#include <string>

namespace Raw2DDManager {

enum class AppLanguage {
    Japanese,
    English
};

class I18n {
public:
    static AppLanguage currentLanguage();
    static bool isEnglish();
    static void setLanguage(AppLanguage lang);

    static const char* tr(const char* jp_text);
    static std::string trS(const char* jp_text);
    static std::string translateStd(const std::string& jp_text);
};

} // namespace Raw2DDManager

#endif // I18N_H
