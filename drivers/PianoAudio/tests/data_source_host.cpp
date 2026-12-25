/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the IOAudio2 DataSource selector publication
 * (AUDIO-003): lightweight CoreFoundation-style mocks stand in for
 * OSDictionary/OSNumber/OSString/OSArray/OSBoolean, so the very template
 * PianoAudioDevice.cpp compiles for the kext is exercised here under
 * -fsanitize=address,undefined. Mirrors the 27.3 HALS_IOA2Control::
 * GetPropertyData contract: a control answers a query only when the scope
 * matches and the value resolves to a named selector item. */
#include "AudioDataSource.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

/* IOAudio2 FourCCs, mirrored from the kext contract (AudioControl.h scope
 * tokens; AudioHardwareBase.h selector classes and property keys). */
constexpr uint32_t kScopeOutput = 0x6f757470U;        /* 'outp' */
constexpr uint32_t kScopeInput = 0x696e7074U;         /* 'inpt' */
constexpr uint32_t kSourceMic = 0x696d6963U;          /* 'imic' */
constexpr uint32_t kSourceSpk = 0x6973706bU;          /* 'ispk' */
constexpr uint32_t kBaseClass = 0x736c6374U;          /* 'slct' */
constexpr uint32_t kClassId = 0x64737263U;            /* 'dsrc' */
constexpr uint32_t kPropCurrentItem = 0x73636369U;    /* 'scci' */
constexpr uint32_t kPropAvailableItems = 0x73636169U; /* 'scai' */
constexpr uint32_t kPropItemName = 0x7363696eU;       /* 'scin' */
constexpr uint32_t kControlId = 3;                    /* ControlDataSource */

struct Mock {
    virtual ~Mock() = default;
    void release() const {}
};

class MockNumber : public Mock {
public:
    uint64_t value;
    unsigned bits;
    MockNumber(uint64_t v, unsigned b) : value(v), bits(b) {}
    static MockNumber *withNumber(uint64_t v, unsigned b) { return new MockNumber(v, b); }
};

class MockString : public Mock {
public:
    std::string text;
    explicit MockString(const char *s) : text(s) {}
    static MockString *withCString(const char *s) { return new MockString(s); }
};

class MockBoolean : public Mock {
public:
    bool value;
    explicit MockBoolean(bool v) : value(v) {}
};

class MockArray : public Mock {
public:
    std::vector<Mock *> items;
    ~MockArray() override { for (Mock *m : items) delete m; }
    static MockArray *withCapacity(unsigned) { return new MockArray; }
    bool setObject(Mock *m) { items.push_back(m); return true; }
};

class MockDict : public Mock {
public:
    std::map<std::string, Mock *> values;
    ~MockDict() override { for (auto &entry : values) delete entry.second; }
    static MockDict *withCapacity(unsigned) { return new MockDict; }
    template <class T>
    bool setObject(const char *key, const T *value) {
        auto it = values.find(key);
        if (it != values.end()) delete it->second;
        values[key] = static_cast<Mock *>(const_cast<T *>(value));
        return true;
    }
    MockNumber *number(const char *key) const {
        auto it = values.find(key);
        return it == values.end() ? nullptr : dynamic_cast<MockNumber *>(it->second);
    }
    MockString *string(const char *key) const {
        auto it = values.find(key);
        return it == values.end() ? nullptr : dynamic_cast<MockString *>(it->second);
    }
    MockBoolean *boolean(const char *key) const {
        auto it = values.find(key);
        return it == values.end() ? nullptr : dynamic_cast<MockBoolean *>(it->second);
    }
    MockArray *array(const char *key) const {
        auto it = values.find(key);
        return it == values.end() ? nullptr : dynamic_cast<MockArray *>(it->second);
    }
};

/* The 27.3 HAL lookup: the control answers only when the query scope equals
 * the control scope and the value matches one named selector item. */
MockDict *lookup_data_source(MockDict *control, uint32_t scope, uint32_t value) {
    if (!control) return nullptr;
    const MockNumber *cs = control->number("scope");
    if (!cs || cs->value != scope) return nullptr;
    /* 'scci' chain: the control's current value must match the query before
     * any selector name resolves (HALS_IOA2Control::GetPropertyData). */
    const MockNumber *cur = control->number("value");
    if (!cur || cur->value != value) return nullptr;
    MockArray *selectors = control->array("selectors");
    if (!selectors) return nullptr;
    for (Mock *item : selectors->items) {
        auto *d = dynamic_cast<MockDict *>(item);
        if (!d) continue;
        if (const MockNumber *n = d->number("value")) {
            if (n->value == value) return d;
        }
    }
    return nullptr;
}

bool check_direction(bool input) {
    const uint32_t scope = input ? kScopeInput : kScopeOutput;
    const uint32_t source = input ? kSourceMic : kSourceSpk;
    const char *want_name = input ? "Internal Microphone" : "Internal Speakers";
    MockArray controls;
    /* Heap-allocated: the control dict owns (and deletes) its values, exactly
     * like the kext's setObject retain / release contract. */
    const MockBoolean *read_only = new MockBoolean(true);
    piano_audio_add_data_source<MockDict, MockNumber, MockString>(
        &controls, kControlId, input, read_only,
        [](MockDict *d, const char *key, uint32_t v) {
            MockNumber *n = MockNumber::withNumber(v, 32);
            return d->setObject(key, n);
        });
    if (controls.items.size() != 1) return false;
    auto *control = dynamic_cast<MockDict *>(controls.items[0]);
    if (!control) return false;

    const MockNumber *id = control->number("control ID");
    const MockNumber *base = control->number("base class");
    const MockNumber *cls = control->number("class");
    const MockNumber *element = control->number("element");
    const MockNumber *scope_n = control->number("scope");
    const MockNumber *value_n = control->number("value");
    const MockBoolean *ro = control->boolean("read only");
    if (!id || id->value <= 2) return false;
    if (!base || base->value != kBaseClass) return false;
    if (!cls || cls->value != kClassId) return false;
    if (!element || element->value != 0) return false;
    if (!scope_n || scope_n->value != scope) return false;
    if (!value_n || value_n->value != source) return false;
    if (!ro || ro->value != true) return false;

    MockArray *props = control->array("property selectors");
    if (!props || props->items.size() != 3) return false;
    const uint32_t want_props[] = {kPropCurrentItem, kPropAvailableItems, kPropItemName};
    for (uint32_t want : want_props) {
        bool found = false;
        for (Mock *m : props->items) {
            if (const auto *n = dynamic_cast<MockNumber *>(m)) {
                found = found || n->value == want;
            }
        }
        if (!found) return false;
    }

    MockArray *selectors = control->array("selectors");
    if (!selectors || selectors->items.size() != 1) return false;
    auto *item = dynamic_cast<MockDict *>(selectors->items[0]);
    if (!item) return false;
    const MockNumber *item_value = item->number("value");
    const MockString *item_name = item->string("name");
    if (!item_value || item_value->value != source) return false;
    if (!item_name || item_name->text != want_name) return false;

    /* Same-direction query resolves; the cross-direction scope returns empty. */
    if (!lookup_data_source(control, scope, source)) return false;
    if (lookup_data_source(control, input ? kScopeOutput : kScopeInput, source)) {
        return false;
    }

    /* Tampered value: the selector no longer resolves. */
    control->setObject("value", MockNumber::withNumber(0, 32));
    if (lookup_data_source(control, scope, source)) return false;
    return true;
}

} // namespace

int main() {
    /* Both directions always run (no short-circuit between them). */
    const bool outp_ok = check_direction(false);
    const bool inpt_ok = check_direction(true);
    if (!outp_ok || !inpt_ok) {
        std::fprintf(stderr, "audio data source: FAIL\n");
        return 1;
    }
    std::printf("audio data source: PASS (named, read-only, scoped Mic and Speaker)\n");
    return 0;
}
