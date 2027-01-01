#pragma once
#include <windows.h>
#include <mfobjects.h>

// Forwards every IMFAttributes method to `store`, a Microsoft::WRL::ComPtr<IMFAttributes> created with
// MFCreateAttributes. Used inside the class body; `store` may be declared after the macro.
#define VC_FORWARD_ATTRIBUTES(store)                                                                        \
    STDMETHODIMP GetItem(REFGUID key, PROPVARIANT* value) override { return (store)->GetItem(key, value); }  \
    STDMETHODIMP GetItemType(REFGUID key, MF_ATTRIBUTE_TYPE* type) override { return (store)->GetItemType(key, type); } \
    STDMETHODIMP CompareItem(REFGUID key, REFPROPVARIANT value, BOOL* result) override { return (store)->CompareItem(key, value, result); } \
    STDMETHODIMP Compare(IMFAttributes* theirs, MF_ATTRIBUTES_MATCH_TYPE matchType, BOOL* result) override { return (store)->Compare(theirs, matchType, result); } \
    STDMETHODIMP GetUINT32(REFGUID key, UINT32* value) override { return (store)->GetUINT32(key, value); }    \
    STDMETHODIMP GetUINT64(REFGUID key, UINT64* value) override { return (store)->GetUINT64(key, value); }    \
    STDMETHODIMP GetDouble(REFGUID key, double* value) override { return (store)->GetDouble(key, value); }    \
    STDMETHODIMP GetGUID(REFGUID key, GUID* value) override { return (store)->GetGUID(key, value); }          \
    STDMETHODIMP GetStringLength(REFGUID key, UINT32* length) override { return (store)->GetStringLength(key, length); } \
    STDMETHODIMP GetString(REFGUID key, LPWSTR value, UINT32 size, UINT32* length) override { return (store)->GetString(key, value, size, length); } \
    STDMETHODIMP GetAllocatedString(REFGUID key, LPWSTR* value, UINT32* length) override { return (store)->GetAllocatedString(key, value, length); } \
    STDMETHODIMP GetBlobSize(REFGUID key, UINT32* size) override { return (store)->GetBlobSize(key, size); }   \
    STDMETHODIMP GetBlob(REFGUID key, UINT8* value, UINT32 size, UINT32* blobSize) override { return (store)->GetBlob(key, value, size, blobSize); } \
    STDMETHODIMP GetAllocatedBlob(REFGUID key, UINT8** value, UINT32* size) override { return (store)->GetAllocatedBlob(key, value, size); } \
    STDMETHODIMP GetUnknown(REFGUID key, REFIID iid, LPVOID* value) override { return (store)->GetUnknown(key, iid, value); } \
    STDMETHODIMP SetItem(REFGUID key, REFPROPVARIANT value) override { return (store)->SetItem(key, value); }   \
    STDMETHODIMP DeleteItem(REFGUID key) override { return (store)->DeleteItem(key); }                        \
    STDMETHODIMP DeleteAllItems() override { return (store)->DeleteAllItems(); }                              \
    STDMETHODIMP SetUINT32(REFGUID key, UINT32 value) override { return (store)->SetUINT32(key, value); }     \
    STDMETHODIMP SetUINT64(REFGUID key, UINT64 value) override { return (store)->SetUINT64(key, value); }     \
    STDMETHODIMP SetDouble(REFGUID key, double value) override { return (store)->SetDouble(key, value); }     \
    STDMETHODIMP SetGUID(REFGUID key, REFGUID value) override { return (store)->SetGUID(key, value); }        \
    STDMETHODIMP SetString(REFGUID key, LPCWSTR value) override { return (store)->SetString(key, value); }    \
    STDMETHODIMP SetBlob(REFGUID key, const UINT8* value, UINT32 size) override { return (store)->SetBlob(key, value, size); } \
    STDMETHODIMP SetUnknown(REFGUID key, IUnknown* value) override { return (store)->SetUnknown(key, value); } \
    STDMETHODIMP LockStore() override { return (store)->LockStore(); }                                        \
    STDMETHODIMP UnlockStore() override { return (store)->UnlockStore(); }                                    \
    STDMETHODIMP GetCount(UINT32* count) override { return (store)->GetCount(count); }                        \
    STDMETHODIMP GetItemByIndex(UINT32 index, GUID* key, PROPVARIANT* value) override { return (store)->GetItemByIndex(index, key, value); } \
    STDMETHODIMP CopyAllItems(IMFAttributes* destination) override { return (store)->CopyAllItems(destination); }
