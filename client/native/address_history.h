#pragma once

#include "preferences.h"
#include <cstdio>
#include <utility>
#include <vector>

class AddressHistory {
public:
    void open(std::wstring path) {
        entries_.clear();
        path_ = std::move(path);
        if (path_.empty()) return;
        FILE* file = nullptr;
        if (_wfopen_s(&file, path_.c_str(), L"rt, ccs=UTF-8")) return;
        wchar_t line[2051];
        while (entries_.size() < limit && fgetws(line, 2051, file)) {
            std::wstring url(line);
            if (!url.ends_with(L'\n')) break;
            url.pop_back();
            if (eligible(url)) entries_.push_back(std::move(url));
        }
        fclose(file);
    }

    bool clear() {
        entries_.clear();
        return path_.empty() || DeleteFileW(path_.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
    }

    void remember(std::wstring url) {
        if (path_.empty()) return;
        auto end = url.find_first_of(L"?#");
        if (end != url.npos) url.resize(end);
        if (!eligible(url) || (!entries_.empty() && entries_.front() == url)) return;
        std::erase(entries_, url);
        entries_.insert(entries_.begin(), std::move(url));
        if (entries_.size() > limit) entries_.pop_back();
        FILE* file = nullptr;
        if (_wfopen_s(&file, path_.c_str(), L"wt, ccs=UTF-8")) return;
        for (const auto& entry : entries_) fwprintf(file, L"%ls\n", entry.c_str());
        fclose(file);
    }

    struct Completion {
        std::wstring url;
        std::wstring suffix;
    };

    Completion complete(const std::wstring& prefix) const {
        if (prefix.empty()) return {};
        bool scheme = !_wcsnicmp(prefix.c_str(), L"http:", 5) || !_wcsnicmp(prefix.c_str(), L"https:", 6);
        for (const auto& url : entries_) {
            size_t host = url.find(L"://") + 3;
            if (scheme && (prefix.size() <= host || _wcsnicmp(url.c_str(), prefix.c_str(), host))) continue;
            size_t typed = scheme ? host : 0;
            size_t length = prefix.size() - typed;
            size_t path = url.find(L'/', host);
            auto matches = [&](size_t start) {
                if (url.size() <= start + length) return false;
                // Host names ignore case. Paths can be case-sensitive.
                size_t count = std::min(length, path - start);
                return !_wcsnicmp(url.c_str() + start, prefix.c_str() + typed, count) &&
                       !url.compare(start + count, length - count, prefix, typed + count);
            };
            if (matches(host)) return {url, url.substr(host + length)};
            if (!_wcsnicmp(url.c_str() + host, L"www.", 4) && matches(host + 4))
                return {url, url.substr(host + 4 + length)};
        }
        return {};
    }

private:
    static bool eligible(const std::wstring& url) {
        return url.size() <= 2048 && url != prefs::kBlankPage &&
               url.find_first_of(L"?#") == url.npos && prefs::validUrl(url);
    }

    static constexpr size_t limit = 100;
    std::wstring path_;
    std::vector<std::wstring> entries_;
};
