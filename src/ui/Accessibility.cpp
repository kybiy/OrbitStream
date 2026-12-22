#include "ui/Accessibility.h"

#include <oleacc.h>

#include <atomic>

#pragma comment(lib, "oleacc.lib")

namespace orbit::ui {
namespace {

LONG RoleOf(Role r) {
    switch (r) {
        case Role::Button: return ROLE_SYSTEM_PUSHBUTTON;
        case Role::Link: return ROLE_SYSTEM_LINK;
        case Role::TextField: return ROLE_SYSTEM_TEXT;
        case Role::CheckBox: return ROLE_SYSTEM_CHECKBUTTON;
        case Role::ListItem: return ROLE_SYSTEM_LISTITEM;
        case Role::Tab: return ROLE_SYSTEM_PAGETAB;
        case Role::Slider: return ROLE_SYSTEM_SLIDER;
        case Role::ComboBox: return ROLE_SYSTEM_COMBOBOX;
        case Role::MenuItem: return ROLE_SYSTEM_MENUITEM;
        case Role::Heading: return ROLE_SYSTEM_STATICTEXT;
        default: return ROLE_SYSTEM_GROUPING;
    }
}

class ClientAccessible final : public IAccessible {
public:
    explicit ClientAccessible(AccessibleTree* tree) : tree_(tree), snap_(tree->Get()) {}

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDispatch || riid == IID_IAccessible) {
            *out = static_cast<IAccessible*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs_;
        if (r == 0) delete this;
        return r;
    }
    // IDispatch (not used by MSAA clients)
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* n) override {
        if (n) *n = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return E_NOTIMPL;
    }

    // IAccessible
    HRESULT STDMETHODCALLTYPE get_accParent(IDispatch** parent) override {
        return ::AccessibleObjectFromWindow(tree_->Hwnd(), static_cast<DWORD>(OBJID_WINDOW), IID_IDispatch,
                                            reinterpret_cast<void**>(parent));
    }
    HRESULT STDMETHODCALLTYPE get_accChildCount(long* count) override {
        if (!count) return E_POINTER;
        *count = static_cast<long>(snap_.elements.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accChild(VARIANT, IDispatch** child) override {
        if (child) *child = nullptr;
        return S_FALSE;  // children are simple elements
    }
    HRESULT STDMETHODCALLTYPE get_accName(VARIANT v, BSTR* name) override {
        if (!name) return E_POINTER;
        *name = nullptr;
        if (v.vt == VT_I4 && v.lVal == CHILDID_SELF) {
            wchar_t title[256] = {};
            ::GetWindowTextW(tree_->Hwnd(), title, 255);
            *name = ::SysAllocString(title);
            return S_OK;
        }
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        if (e->name.empty()) return S_FALSE;
        *name = ::SysAllocStringLen(e->name.data(), static_cast<UINT>(e->name.size()));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accValue(VARIANT v, BSTR* value) override {
        if (!value) return E_POINTER;
        *value = nullptr;
        const Element* e = At(v);
        if (!e || e->value.empty()) return S_FALSE;
        *value = ::SysAllocStringLen(e->value.data(), static_cast<UINT>(e->value.size()));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accDescription(VARIANT, BSTR* d) override {
        if (d) *d = nullptr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accRole(VARIANT v, VARIANT* role) override {
        if (!role) return E_POINTER;
        role->vt = VT_I4;
        if (v.vt == VT_I4 && v.lVal == CHILDID_SELF) {
            role->lVal = ROLE_SYSTEM_CLIENT;
            return S_OK;
        }
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        role->lVal = RoleOf(e->role);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accState(VARIANT v, VARIANT* state) override {
        if (!state) return E_POINTER;
        state->vt = VT_I4;
        state->lVal = 0;
        if (v.vt == VT_I4 && v.lVal == CHILDID_SELF) {
            state->lVal = STATE_SYSTEM_FOCUSABLE;
            return S_OK;
        }
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        long s = 0;
        if (e->focusable) s |= STATE_SYSTEM_FOCUSABLE;
        if (e->id == snap_.focused) s |= STATE_SYSTEM_FOCUSED;
        if (e->checked) s |= STATE_SYSTEM_CHECKED;
        if (e->selected) s |= STATE_SYSTEM_SELECTED;
        if (e->disabled) s |= STATE_SYSTEM_UNAVAILABLE;
        if (e->visible.w <= 0 || e->visible.h <= 0) s |= STATE_SYSTEM_OFFSCREEN;
        if (e->role == Role::Heading) s |= STATE_SYSTEM_READONLY;
        state->lVal = s;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accHelp(VARIANT, BSTR* h) override {
        if (h) *h = nullptr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accHelpTopic(BSTR*, VARIANT, long*) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accKeyboardShortcut(VARIANT, BSTR* k) override {
        if (k) *k = nullptr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accFocus(VARIANT* focus) override {
        if (!focus) return E_POINTER;
        for (std::size_t i = 0; i < snap_.elements.size(); ++i) {
            if (snap_.elements[i].id == snap_.focused) {
                focus->vt = VT_I4;
                focus->lVal = static_cast<long>(i + 1);
                return S_OK;
            }
        }
        focus->vt = VT_I4;
        focus->lVal = CHILDID_SELF;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accSelection(VARIANT* sel) override {
        if (sel) sel->vt = VT_EMPTY;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accDefaultAction(VARIANT v, BSTR* action) override {
        if (!action) return E_POINTER;
        *action = nullptr;
        const Element* e = At(v);
        if (!e || e->role == Role::Heading || e->role == Role::TextField) return S_FALSE;
        *action = ::SysAllocString(e->role == Role::CheckBox ? L"Toggle" : L"Press");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accSelect(long flags, VARIANT v) override {
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        if ((flags & SELFLAG_TAKEFOCUS) && tree_->onFocus) tree_->onFocus(e->id);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accLocation(long* x, long* y, long* w, long* h, VARIANT v) override {
        if (!x || !y || !w || !h) return E_POINTER;
        POINT origin{0, 0};
        ::ClientToScreen(tree_->Hwnd(), &origin);
        if (v.vt == VT_I4 && v.lVal == CHILDID_SELF) {
            RECT rc{};
            ::GetClientRect(tree_->Hwnd(), &rc);
            *x = origin.x;
            *y = origin.y;
            *w = rc.right;
            *h = rc.bottom;
            return S_OK;
        }
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        const Rect& r = e->visible.w > 0 ? e->visible : e->rect;
        *x = origin.x + static_cast<long>(r.x * snap_.scale);
        *y = origin.y + static_cast<long>(r.y * snap_.scale);
        *w = static_cast<long>(r.w * snap_.scale);
        *h = static_cast<long>(r.h * snap_.scale);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accNavigate(long dir, VARIANT start, VARIANT* end) override {
        if (!end) return E_POINTER;
        end->vt = VT_EMPTY;
        const long n = static_cast<long>(snap_.elements.size());
        long cur = (start.vt == VT_I4) ? start.lVal : CHILDID_SELF;
        long next = 0;
        switch (dir) {
            case NAVDIR_FIRSTCHILD: next = n > 0 ? 1 : 0; break;
            case NAVDIR_LASTCHILD: next = n; break;
            case NAVDIR_NEXT: next = cur > 0 && cur < n ? cur + 1 : 0; break;
            case NAVDIR_PREVIOUS: next = cur > 1 ? cur - 1 : 0; break;
            default: return E_NOTIMPL;
        }
        if (next <= 0) return S_FALSE;
        end->vt = VT_I4;
        end->lVal = next;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accHitTest(long sx, long sy, VARIANT* child) override {
        if (!child) return E_POINTER;
        POINT pt{sx, sy};
        ::ScreenToClient(tree_->Hwnd(), &pt);
        const Point p{static_cast<float>(pt.x) / snap_.scale, static_cast<float>(pt.y) / snap_.scale};
        for (long i = static_cast<long>(snap_.elements.size()); i >= 1; --i) {
            const auto& e = snap_.elements[static_cast<std::size_t>(i - 1)];
            if (e.visible.w > 0 && e.visible.Contains(p)) {
                child->vt = VT_I4;
                child->lVal = i;
                return S_OK;
            }
        }
        child->vt = VT_I4;
        child->lVal = CHILDID_SELF;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accDoDefaultAction(VARIANT v) override {
        const Element* e = At(v);
        if (!e) return E_INVALIDARG;
        if (e->disabled) return E_FAIL;
        if (tree_->onActivate) tree_->onActivate(e->id);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_accName(VARIANT, BSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_accValue(VARIANT, BSTR) override { return E_NOTIMPL; }

private:
    const Element* At(const VARIANT& v) const {
        if (v.vt != VT_I4 || v.lVal <= 0 || v.lVal > static_cast<long>(snap_.elements.size())) return nullptr;
        return &snap_.elements[static_cast<std::size_t>(v.lVal - 1)];
    }
    std::atomic<ULONG> refs_{1};
    AccessibleTree* tree_;
    AccessibleTree::Snapshot snap_;
};

}  // namespace

void AccessibleTree::Publish(const std::vector<Element>& elements, float scale, std::uint64_t focusedId) {
    long focusIndex = 0;
    bool focusChanged = false;
    {
        std::lock_guard lock(mutex_);
        snap_.elements.clear();
        for (const auto& e : elements) {
            if (e.scrollArea || e.blocker || (e.name.empty() && e.role != Role::TextField)) continue;
            snap_.elements.push_back(e);
            if (e.id == focusedId) focusIndex = static_cast<long>(snap_.elements.size());
        }
        snap_.scale = scale > 0 ? scale : 1.0f;
        focusChanged = snap_.focused != focusedId;
        snap_.focused = focusedId;
    }
    if (focusChanged && focusIndex > 0) ::NotifyWinEvent(EVENT_OBJECT_FOCUS, hwnd_, OBJID_CLIENT, focusIndex);
}

AccessibleTree::Snapshot AccessibleTree::Get() const {
    std::lock_guard lock(mutex_);
    return snap_;
}

LRESULT AccessibleTree::HandleGetObject(WPARAM wp, LPARAM lp) {
    if (static_cast<LONG>(lp) != static_cast<LONG>(OBJID_CLIENT)) return 0;
    auto* acc = new ClientAccessible(this);
    const LRESULT r = ::LresultFromObject(IID_IAccessible, wp, acc);
    acc->Release();
    return r;
}

}  // namespace orbit::ui
