// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <atomic>
#include <list>
#include <mutex>
#include <utility>
#include "input_common/keyboard.h"

namespace InputCommon {

struct KeyButtonPair {
    explicit KeyButtonPair(int key_code_) : key_code(key_code_) {}
    int key_code;
    std::atomic<bool> status{false};
    std::atomic<u64> press_count{0}; ///< Number of presses so far, incremented before status
};

class KeyButton final : public Input::ButtonDevice {
public:
    explicit KeyButton(KeyButtonPair& pair_)
        : pair(pair_), seen_press_count(pair_.press_count.load()) {}

    ~KeyButton() override = default;

    bool GetStatus() const override {
        const bool pressed = pair.status.load();
        const u64 press_count = pair.press_count.load();
        // Make sure presses that are shorter than the read period are also seen.
        const bool pressed_since_read = press_count != seen_press_count;
        seen_press_count = press_count;
        return pressed || pressed_since_read;
    }

private:
    KeyButtonPair& pair;
    mutable u64 seen_press_count;
};

class KeyButtonList {
public:
    KeyButtonPair& AddKeyButton(int key_code) {
        std::lock_guard guard{mutex};
        auto it = std::find_if(list.begin(), list.end(), [key_code](const KeyButtonPair& pair) {
            return pair.key_code == key_code;
        });
        if (it == list.end()) {
            return list.emplace_back(key_code);
        }
        return *it;
    }

    void ChangeKeyStatus(int key_code, bool pressed) {
        std::lock_guard guard{mutex};
        for (KeyButtonPair& pair : list) {
            if (pair.key_code == key_code)
                SetStatus(pair, pressed);
        }
    }

    void ChangeAllKeyStatus(bool pressed) {
        std::lock_guard guard{mutex};
        for (KeyButtonPair& pair : list) {
            SetStatus(pair, pressed);
        }
    }

private:
    static void SetStatus(KeyButtonPair& pair, bool pressed) {
        // Count the press before publishing it: a reader that sees the press then also sees its
        // count, so the same press is never reported twice.
        if (pressed && !pair.status.load()) {
            pair.press_count.fetch_add(1);
        }
        pair.status.store(pressed);
    }

    std::mutex mutex;
    std::list<KeyButtonPair> list;
};

Keyboard::Keyboard() : key_button_list{std::make_shared<KeyButtonList>()} {}

std::unique_ptr<Input::ButtonDevice> Keyboard::Create(const Common::ParamPackage& params) {
    int key_code = params.Get("code", 0);
    auto& pair = key_button_list->AddKeyButton(key_code);
    return std::make_unique<KeyButton>(pair);
}

void Keyboard::PressKey(int key_code) {
    key_button_list->ChangeKeyStatus(key_code, true);
}

void Keyboard::ReleaseKey(int key_code) {
    key_button_list->ChangeKeyStatus(key_code, false);
}

void Keyboard::ReleaseAllKeys() {
    key_button_list->ChangeAllKeyStatus(false);
}

} // namespace InputCommon
