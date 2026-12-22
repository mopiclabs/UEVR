#pragma once
// Repro stand-in for kananlib's PointerHook: the same swap (VirtualProtect + interlocked exchange), header-only.
#include <stdexcept>

#include <Windows.h>

class PointerHook {
public:
    PointerHook(void** old_ptr, void* new_ptr) : m_replace_ptr{old_ptr}, m_destination{new_ptr} {
        if (old_ptr == nullptr) {
            throw std::invalid_argument("old_ptr cannot be nullptr");
        }

        DWORD old{};
        if (!VirtualProtect(old_ptr, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
            throw std::runtime_error("VirtualProtect failed");
        }

        do {
            m_original = *old_ptr;
        } while (InterlockedCompareExchangePointer(old_ptr, new_ptr, m_original) != m_original);

        VirtualProtect(old_ptr, sizeof(void*), old, &old);
    }

    virtual ~PointerHook() {
        DWORD old{};
        if (*m_replace_ptr == m_destination && VirtualProtect(m_replace_ptr, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
            *m_replace_ptr = m_original;
            VirtualProtect(m_replace_ptr, sizeof(void*), old, &old);
        }
    }

    template <typename T>
    T get_original() const {
        return (T)m_original;
    }

private:
    void** m_replace_ptr{};
    void* m_original{};
    void* m_destination{};
};
