#pragma once
#include <array>
#include <bitset>
#include <type_traits>
#include <vector>

namespace bvn {
// Capture modifiers at message time. The Windows queue can deliver the whole
// chord before the next frame. Modifier state read at dispatch loses that chord.
class FlashApi;
struct StageKey {
    void dispatch(FlashApi& api) const;
    int code=0;
    bool down=false;
    unsigned char location=0;
    bool shift=false,ctrl=false,alt=false,caps=false;

    static StageKey fromMessage(int vk,bool pressed,unsigned scan,bool extended,
                                bool shift,bool ctrl,bool alt,bool caps) {
        StageKey k{vk,pressed,0,shift,ctrl,alt,caps};
        if (vk==16) k.location=scan==0x36 ? 2 : 1;             // Shift
        else if (vk==17 || vk==18) k.location=extended ? 2 : 1; // Ctrl, Alt
        else if (vk==160 || vk==162 || vk==164) k.location=1;
        else if (vk==161 || vk==163 || vk==165) k.location=2;
        else if ((vk>=96 && vk<=111) || vk==144 || (vk==13 && extended) ||
                 ((vk==12 || (vk>=33 && vk<=40) || vk==45 || vk==46) && !extended && scan))
            k.location=3;
        return k;
    }
    // KeyboardEvent.charCode uses English key values even with another
    // input layout. Text input from an IME belongs to a separate event.
    int character() const {
        if (code>='A' && code<='Z') return shift!=caps ? code : code+32;
        if (code>='0' && code<='9') return shift ? ")!@#$%^&*("[code-'0'] : code;
        if (code>=96 && code<=105) return code-96+'0';
        if (code>=106 && code<=111) return "*+\r-./"[code-106];
        if (code>=186 && code<=192)
            return (shift ? ":+<_>?~" : ";=,-./`")[code-186];
        if (code>=219 && code<=222)
            return (shift ? "{|}\"" : "[\\]'")[code-219];
        return code==8 || code==9 || code==13 || code==27 || code==32 ? code : 0;
    }
};

// AS3 keyboard listeners see ordered events, including typematic KEY_DOWN.
// The game's per-frame polling also needs one tick to see a short press.
class StageKeyboard {
    std::vector<StageKey> pending_, batch_;
    std::bitset<256> held_, delayedUp_;
    std::array<StageKey,256> last_{};
public:
    void push(StageKey key) {
        if (key.code>=0 && key.code<256) pending_.push_back(key);
    }
    void push(int key,bool down) {
        push(StageKey::fromMessage(key,down,0,false,false,false,false,false));
    }
    void loseFocus() {
        pending_.clear();
        delayedUp_ = held_;
        for (auto& key:last_) key.ctrl=key.shift=key.alt=false;
    }
    template<class Send> void dispatch(Send send) {
        if (pending_.empty() && delayedUp_.none()) return;
        batch_.clear();
        batch_.swap(pending_); // New Win32 messages belong to the next tick.
        std::bitset<256> pressed;
        auto notify=[&](StageKey event) {
            if constexpr (std::is_invocable_v<Send,const StageKey&>) send(event);
            else send(event.code,event.down);
        };
        auto release=[&](int key) {
            held_.reset(key);
            delayedUp_.reset(key);
            auto event=last_[key];
            event.down=false;
            notify(event);
        };
        if (delayedUp_.any())
            for (int key=0; key<256; ++key) if (delayedUp_[key]) release(key);
        for (auto event:batch_) {
            int key=event.code;
            if (event.down) {
                // Consecutive quick taps must keep their intervening release.
                if (delayedUp_[key]) release(key);
                if (!held_[key]) pressed.set(key);
                held_.set(key);
                last_[key]=event;
                notify(event);
            } else if (held_[key]) {
                last_[key]=event;
                if (pressed[key]) delayedUp_.set(key);
                else release(key);
            }
        }
    }
};
} // namespace bvn
