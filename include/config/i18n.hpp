/**
 * Lollypop C++ - Internationalization Support
 * Basic gettext wrapper for translations.
 */

#pragma once

#include <libintl.h>
#include <locale.h>

#ifndef GETTEXT_PACKAGE
#define GETTEXT_PACKAGE "lollypop-cpp"
#endif
#ifndef LOCALEDIR
#define LOCALEDIR "/usr/share/locale"
#endif

namespace lollypop {

// Initialize gettext for the application
inline void init_i18n() {
    setlocale(LC_ALL, "");
    bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
    textdomain(GETTEXT_PACKAGE);
}

// Translation function - wraps gettext
inline const char* tr(const char* msgid) {
    return gettext(msgid);
}

// Translation function for context
inline const char* tr_context(const char* context, const char* msgid) {
    (void)context;
    return dgettext(GETTEXT_PACKAGE, msgid);
}

// Plural form translation
inline const char* tr_plural(const char* msgid, const char* msgid_plural, unsigned long n) {
    return ngettext(msgid, msgid_plural, n);
}

} // namespace lollypop

// Convenience macros for use in source files
#ifdef _
#undef _
#endif
#define _(String) ::lollypop::tr(String)
#define N_(String) (String)  // Mark for extraction but don't translate
#define C_(Context, String) ::lollypop::tr_context(Context, String)
#define P_(Singular, Plural, N) ::lollypop::tr_plural(Singular, Plural, N)