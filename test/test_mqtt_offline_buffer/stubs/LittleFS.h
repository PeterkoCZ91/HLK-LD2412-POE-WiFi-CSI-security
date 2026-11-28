// Host stub: in-memory single-file LittleFS with the subset used by MQTTOfflineBuffer.
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct StubFs {
    std::map<std::string, std::vector<uint8_t>> files;
};
inline StubFs& stubFs() { static StubFs fs; return fs; }

class File {
public:
    File() = default;
    File(std::vector<uint8_t>* data) : _d(data) {}
    explicit operator bool() const { return _d != nullptr; }
    bool seek(size_t pos) { if (!_d) return false; _pos = pos; return true; }
    size_t read(uint8_t* buf, size_t n) {
        if (!_d || _pos >= _d->size()) return 0;
        size_t avail = _d->size() - _pos;
        if (n > avail) n = avail;
        memcpy(buf, _d->data() + _pos, n);
        _pos += n;
        return n;
    }
    size_t write(const uint8_t* buf, size_t n) {
        if (!_d) return 0;
        if (_pos + n > _d->size()) _d->resize(_pos + n);
        memcpy(_d->data() + _pos, buf, n);
        _pos += n;
        return n;
    }
    void close() { _d = nullptr; }
private:
    std::vector<uint8_t>* _d = nullptr;
    size_t _pos = 0;
};

class LittleFSStub {
public:
    bool begin(bool = false) { return true; }
    bool exists(const char* p) { return stubFs().files.count(p) != 0; }
    bool remove(const char* p) { return stubFs().files.erase(p) != 0; }
    File open(const char* p, const char* mode) {
        auto& fs = stubFs();
        if (mode[0] == 'w') { fs.files[p].clear(); return File(&fs.files[p]); }
        auto it = fs.files.find(p);
        if (it == fs.files.end()) return File();
        return File(&it->second);
    }
};
static LittleFSStub LittleFS;
