#pragma once
// [trains] settings: explicit opt-in to the experimental train scheduler (single player and multiplayer, not on a dedicated server).
// Only configuration is consolidated. Runtime eligibility and dispatch guards remain in vehicle_mt.cpp.
#include <windows.h>
#include <cwchar>

namespace train_config_options {
struct Options {
    bool valid=true;
    bool enabled=false;
    bool legacy_chunks=false;
    unsigned budget_us=4000;
};

inline bool number(const wchar_t* p, unsigned min, unsigned max, unsigned& value) {
    if (!*p) return false;
    unsigned n=0;
    for (; *p; ++p) {
        if (*p<L'0' || *p>L'9') return false;
        const unsigned digit=static_cast<unsigned>(*p-L'0');
        if (n>max/10 || (n==max/10 && digit>max%10)) return false;
        n=n*10+digit;
    }
    if (n<min || n>max) return false;
    value=n;
    return true;
}

// Parse decimal milliseconds exactly into integer microseconds (1.000-20.000 ms).
inline bool milliseconds(const wchar_t* p, unsigned& value) {
    const wchar_t* start=p;
    unsigned whole=0, fraction=0, digits=0;
    while (*p>=L'0' && *p<=L'9') {
        whole=whole*10+static_cast<unsigned>(*p-L'0');
        if (whole>20) return false;
        ++p;
    }
    if (p==start) return false;
    if (*p==L'.') {
        ++p;
        while (*p>=L'0' && *p<=L'9') {
            if (++digits>3) return false;
            fraction=fraction*10+static_cast<unsigned>(*p-L'0');
            ++p;
        }
        if (!digits) return false;
    }
    if (*p) return false;
    while (digits<3) {fraction*=10;++digits;}
    const unsigned us=whole*1000+fraction;
    if (us<1000 || us>20000) return false;
    value=us;
    return true;
}

inline Options read(const wchar_t* ini) {
    Options o;
    wchar_t section[4096]{};
    // Reject obsolete configuration rather than silently activating with mixed settings.
    if (GetPrivateProfileSectionW(L"train_parallel",section,4096,ini)!=0) {o.valid=false;return o;}
    const DWORD n=GetPrivateProfileSectionW(L"trains",section,4096,ini);
    if (n>=4094) {o.valid=false;return o;}
    bool seen_enable=false,seen_chunks=false,seen_budget=false;
    for (wchar_t* p=section; *p; p+=std::wcslen(p)+1) {
        // Keep the terminator intact so the iteration can advance to the next entry.
        const wchar_t* eq=std::wcschr(p,L'=');
        if (!eq) {o.valid=false;break;}
        const size_t keylen=static_cast<size_t>(eq-p);
        const wchar_t* value=eq+1;
        auto key=[&](const wchar_t* name) {
            return keylen==std::wcslen(name) && _wcsnicmp(p,name,keylen)==0;
        };
        unsigned enabled=0;
        if (key(L"enabled")) {
            if (seen_enable || !number(value,0,1,enabled)) {o.valid=false;break;}
            seen_enable=true;o.enabled=enabled==1;
        } else if (key(L"auto_chunks")) {
            unsigned legacy=0;
            if (seen_chunks || !number(value,2,16,legacy)) {o.valid=false;break;}
            seen_chunks=true;o.legacy_chunks=true;
        } else if (key(L"logic_delay_budget")) {
            if (seen_budget || !milliseconds(value,o.budget_us)) {o.valid=false;break;}
            seen_budget=true;
        } else {o.valid=false;break;} // No legacy execution path or conflicting old switches.
    }
    if (!o.valid) o.enabled=false;
    return o;
}
} // namespace train_config_options
