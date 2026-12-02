#include "inject.h"

#include <algorithm>
#include <cstdlib>

InputInjector::~InputInjector() {
    releaseAll();
    if (penDev_) DestroySyntheticPointerDevice(penDev_);
    if (touchDev_) DestroySyntheticPointerDevice(touchDev_);
}

bool InputInjector::init(RECT monitorRect, const wchar_t* deviceName) {
    rect_ = monitorRect;
    if (deviceName) deviceName_ = deviceName;
    return true;
}

// Re-reads the monitor's current desktop position/size (it changes when the user rearranges monitors).
void InputInjector::refreshRect() const {
    if (deviceName_.empty()) return;
    ULONGLONG now = GetTickCount64();
    if (now - rectCheckedMs_ < 250) return;
    rectCheckedMs_ = now;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsExW(deviceName_.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) || !dm.dmPelsWidth) return;
    RECT r{dm.dmPosition.x, dm.dmPosition.y, dm.dmPosition.x + (LONG)dm.dmPelsWidth,
           dm.dmPosition.y + (LONG)dm.dmPelsHeight};
    if (!EqualRect(&r, &rect_)) {
        LOG("tablet monitor moved to (%ld,%ld) %ldx%ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
        rect_ = r;
    }
}

// Devices are created lazily on the thread that injects: a synthetic pointer device injects only
// from the thread that created it.
bool InputInjector::ensureDevices() {
    if (penDev_ || touchDev_ || triedCreate_) return penDev_ != nullptr;
    triedCreate_ = true;
    penDev_ = CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
    if (!penDev_) LOG("CreateSyntheticPointerDevice(PT_PEN) failed: %lu", GetLastError());
    touchDev_ = CreateSyntheticPointerDevice(PT_TOUCH, kMaxTouch, POINTER_FEEDBACK_DEFAULT);
    if (!touchDev_) LOG("CreateSyntheticPointerDevice(PT_TOUCH) failed: %lu", GetLastError());
    return penDev_ != nullptr;
}

POINT InputInjector::map(float x, float y) const {
    x = std::clamp(x, 0.0f, 1.0f);
    y = std::clamp(y, 0.0f, 1.0f);
    refreshRect();
    LONG w = rect_.right - rect_.left, h = rect_.bottom - rect_.top;
    // Synthetic pointer coordinates are relative to the virtual-screen origin, not desktop coordinates
    // (they differ as soon as a monitor sits left of / above the primary one).
    static const char* raw = std::getenv("TD_RAW_COORDS");
    LONG ox = raw ? 0 : GetSystemMetrics(SM_XVIRTUALSCREEN), oy = raw ? 0 : GetSystemMetrics(SM_YVIRTUALSCREEN);
    return POINT{rect_.left - ox + (LONG)(x * (w - 1) + 0.5f), rect_.top - oy + (LONG)(y * (h - 1) + 0.5f)};
}

void InputInjector::pen(const proto::PenMsg& m) {
    ensureDevices();
    if (!penDev_) return;

    auto inject = [&](POINTER_FLAGS flags, POINT pt, float pressure) {
        POINTER_TYPE_INFO pti{};
        pti.type = PT_PEN;
        POINTER_PEN_INFO& pi = pti.penInfo;
        pi.pointerInfo.pointerType = PT_PEN;
        pi.pointerInfo.pointerId = 0;
        pi.pointerInfo.pointerFlags = flags;
        pi.pointerInfo.ptPixelLocation = pt;
        pi.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
        pi.pressure = (UINT32)std::clamp(pressure * 1024.0f, 0.0f, 1024.0f);
        pi.tiltX = (INT32)std::clamp(m.tiltX, -90.0f, 90.0f);
        pi.tiltY = (INT32)std::clamp(m.tiltY, -90.0f, 90.0f);
        pi.penFlags = PEN_FLAG_NONE;
        if (m.buttons & proto::PB_BARREL) pi.penFlags |= PEN_FLAG_BARREL;
        if (m.buttons & proto::PB_ERASER) pi.penFlags |= PEN_FLAG_ERASER | PEN_FLAG_INVERTED;
        if (!InjectSyntheticPointerInput(penDev_, &pti, 1) && errorsLogged_ < 10) {
            errorsLogged_++;
            LOG("pen inject failed (flags 0x%lx): %lu", (unsigned long)flags, GetLastError());
        }
    };

    POINT pt = map(m.x, m.y);
    const POINTER_FLAGS contact = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON;

    switch (m.action) {
        case proto::PEN_HOVER:
            if (penDown_) {  // missed an UP: lift first
                inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UP, lastPen_, 0);
                penDown_ = false;
            }
            inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0);
            penInRange_ = true;
            break;
        case proto::PEN_DOWN:
            if (!penInRange_) inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0);
            if (penDown_) inject(contact | POINTER_FLAG_UPDATE, pt, m.pressure);
            else inject(contact | POINTER_FLAG_DOWN, pt, m.pressure);
            penInRange_ = penDown_ = true;
            break;
        case proto::PEN_MOVE:
            if (!penDown_) {  // missed a DOWN
                if (!penInRange_) inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, pt, 0);
                inject(contact | POINTER_FLAG_DOWN, pt, m.pressure);
                penInRange_ = penDown_ = true;
            } else {
                inject(contact | POINTER_FLAG_UPDATE, pt, m.pressure);
            }
            break;
        case proto::PEN_UP:
            if (penDown_) inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UP, pt, 0);
            penDown_ = false;
            penInRange_ = true;
            break;
        case proto::PEN_LEAVE:
            if (penDown_) inject(POINTER_FLAG_INRANGE | POINTER_FLAG_UP, lastPen_, 0);
            if (penInRange_ || penDown_) inject(POINTER_FLAG_UPDATE, lastPen_, 0);  // no INRANGE = left
            penDown_ = penInRange_ = false;
            break;
    }
    lastPen_ = pt;
}

void InputInjector::touch(const proto::TouchPt* pts, size_t n) {
    ensureDevices();
    if (!touchDev_) return;

    // Map each Android pointer id onto one of our slots, then inject every active slot.
    for (size_t i = 0; i < n; i++) {
        const auto& p = pts[i];
        int slot = -1;
        for (int s = 0; s < kMaxTouch; s++)
            if (slots_[s].used && slots_[s].androidId == p.id) slot = s;
        if (slot < 0 && p.state == proto::T_DOWN) {
            for (int s = 0; s < kMaxTouch && slot < 0; s++)
                if (!slots_[s].used) slot = s;
        }
        if (slot < 0) continue;
        slots_[slot].androidId = p.id;
        slots_[slot].pt = map(p.x, p.y);
        slots_[slot].nx = p.x;
        slots_[slot].ny = p.y;
        slots_[slot].used = true;
    }

    POINTER_TYPE_INFO arr[kMaxTouch]{};
    int count = 0;
    bool lifted[kMaxTouch]{};
    for (int s = 0; s < kMaxTouch; s++) {
        if (!slots_[s].used) continue;
        uint8_t state = proto::T_MOVE;
        for (size_t i = 0; i < n; i++)
            if (pts[i].id == slots_[s].androidId) state = pts[i].state;

        POINTER_TYPE_INFO& t = arr[count++];
        t.type = PT_TOUCH;
        POINTER_TOUCH_INFO& ti = t.touchInfo;
        ti.pointerInfo.pointerType = PT_TOUCH;
        ti.pointerInfo.pointerId = (UINT32)s;
        ti.pointerInfo.ptPixelLocation = slots_[s].pt;
        ti.touchFlags = TOUCH_FLAG_NONE;
        ti.touchMask = TOUCH_MASK_CONTACTAREA;
        ti.rcContact = {slots_[s].pt.x - 2, slots_[s].pt.y - 2, slots_[s].pt.x + 2, slots_[s].pt.y + 2};
        if (state == proto::T_DOWN)
            ti.pointerInfo.pointerFlags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        else if (state == proto::T_UP) {
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UP;
            lifted[s] = true;
        } else if (state == proto::T_CANCEL) {  // a palm: Windows drops it without a tap or right-click
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            lifted[s] = true;
        } else
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
    }
    if (count && !InjectSyntheticPointerInput(touchDev_, arr, count) && errorsLogged_ < 10) {
        errorsLogged_++;
        LOG("touch inject failed: %lu", GetLastError());
    }
    for (int s = 0; s < kMaxTouch; s++)
        if (lifted[s]) slots_[s].used = false;
}

void InputInjector::releaseAll() {
    if (penDown_ || penInRange_) {
        proto::PenMsg m{};
        m.action = proto::PEN_LEAVE;
        pen(m);
    }
    proto::TouchPt ups[kMaxTouch];
    size_t n = 0;
    for (int s = 0; s < kMaxTouch; s++)
        if (slots_[s].used) ups[n++] = {slots_[s].androidId, proto::T_UP, slots_[s].nx, slots_[s].ny};
    if (n) {
        touch(ups, n);
    }
}
