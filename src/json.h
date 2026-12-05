// Minimal, lenient JSON reader for Marstek Local API replies.
// Lenient on purpose: the firmware has been seen sending invalid literals
// such as `"set_result": ture` (see the API spec examples).
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } t = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;

    const Json* get(const char* key) const {
        if (t != Obj) return nullptr;
        for (auto& p : o)
            if (p.first == key) return &p.second;
        return nullptr;
    }
    // Number field; also accepts numeric strings ("soc" is typed string in the spec).
    bool num(const char* key, double& out) const {
        const Json* v = get(key);
        if (!v) return false;
        if (v->t == Num) { out = v->n; return true; }
        if (v->t == Str && !v->s.empty()) {
            char* end = nullptr;
            double d = strtod(v->s.c_str(), &end);
            if (end && *end == 0) { out = d; return true; }
        }
        return false;
    }
    std::string str(const char* key) const {
        const Json* v = get(key);
        if (!v) return {};
        if (v->t == Str) return v->s;
        if (v->t == Num) {
            char buf[64];
            snprintf(buf, sizeof buf, "%g", v->n);
            return buf;
        }
        return {};
    }
};

class JsonParser {
public:
    static bool parse(const std::string& text, Json& out) {
        JsonParser p(text.c_str(), text.c_str() + text.size());
        p.ws();
        out = p.value(0);
        return p.ok_;
    }

private:
    JsonParser(const char* b, const char* e) : p_(b), e_(e) {}
    const char* p_;
    const char* e_;
    bool ok_ = true;

    void ws() {
        while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) ++p_;
    }
    static void utf8(std::string& s, unsigned cp) {
        if (cp < 0x80) s += char(cp);
        else if (cp < 0x800) { s += char(0xC0 | (cp >> 6)); s += char(0x80 | (cp & 0x3F)); }
        else { s += char(0xE0 | (cp >> 12)); s += char(0x80 | ((cp >> 6) & 0x3F)); s += char(0x80 | (cp & 0x3F)); }
    }
    std::string string() {
        std::string s;
        ++p_;  // opening quote
        while (p_ < e_ && *p_ != '"') {
            char c = *p_++;
            if (c == '\\' && p_ < e_) {
                char x = *p_++;
                switch (x) {
                    case 'n': s += '\n'; break;
                    case 't': s += '\t'; break;
                    case 'r': s += '\r'; break;
                    case 'b': s += '\b'; break;
                    case 'f': s += '\f'; break;
                    case 'u':
                        if (e_ - p_ >= 4) {
                            char hex[5] = {p_[0], p_[1], p_[2], p_[3], 0};
                            utf8(s, unsigned(strtoul(hex, nullptr, 16)));
                            p_ += 4;
                        }
                        break;
                    default: s += x; break;
                }
            } else {
                s += c;
            }
        }
        if (p_ < e_) ++p_; else ok_ = false;
        return s;
    }
    Json value(int depth) {
        Json j;
        if (depth > 32 || p_ >= e_) { ok_ = false; return j; }
        char c = *p_;
        if (c == '{') {
            j.t = Json::Obj;
            ++p_; ws();
            if (p_ < e_ && *p_ == '}') { ++p_; return j; }
            while (ok_ && p_ < e_) {
                ws();
                if (p_ >= e_ || *p_ != '"') { ok_ = false; break; }
                std::string k = string();
                ws();
                if (p_ >= e_ || *p_ != ':') { ok_ = false; break; }
                ++p_; ws();
                j.o.emplace_back(std::move(k), value(depth + 1));
                ws();
                if (p_ < e_ && *p_ == ',') { ++p_; continue; }
                if (p_ < e_ && *p_ == '}') { ++p_; break; }
                ok_ = false;
            }
        } else if (c == '[') {
            j.t = Json::Arr;
            ++p_; ws();
            if (p_ < e_ && *p_ == ']') { ++p_; return j; }
            while (ok_ && p_ < e_) {
                ws();
                j.a.push_back(value(depth + 1));
                ws();
                if (p_ < e_ && *p_ == ',') { ++p_; continue; }
                if (p_ < e_ && *p_ == ']') { ++p_; break; }
                ok_ = false;
            }
        } else if (c == '"') {
            j.t = Json::Str;
            j.s = string();
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            char* end = nullptr;
            j.t = Json::Num;
            j.n = strtod(p_, &end);
            if (!end || end == p_) { ok_ = false; return j; }
            p_ = end;
        } else {
            // bare word: true / false / null, or a misspelling like "ture"
            const char* st = p_;
            while (p_ < e_ && ((*p_ >= 'a' && *p_ <= 'z') || (*p_ >= 'A' && *p_ <= 'Z'))) ++p_;
            std::string w(st, p_);
            if (w.empty()) { ok_ = false; return j; }
            if (w == "null") j.t = Json::Null;
            else { j.t = Json::Bool; j.b = (w == "true" || w == "ture"); }
        }
        return j;
    }
};
