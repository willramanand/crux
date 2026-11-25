/* H9.3 slot_sized: a sized SAL buffer annotation outside the contract table
   (`_Inout_updates_`, `_Outptr_result_buffer_`) still marks a slot's `Y**` as an array, so the
   wrapper keeps raw parameters; `_COM_Outptr_` GetOne is the typed `Com<Y>` form. */
typedef long HRESULT;
typedef unsigned long ULONG;
typedef unsigned int UINT;
typedef struct _GUID {
    unsigned long Data1;
    unsigned short Data2;
    unsigned short Data3;
    unsigned char Data4[8];
} GUID;
typedef GUID IID;
typedef const IID* REFIID;
#define STDMETHODCALLTYPE __stdcall
#define DEFINE_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) extern const GUID name
#define _Inout_updates_(n)
#define _Outptr_result_buffer_(n)
#define _COM_Outptr_
#define _Inout_
#define _Out_
#define __RPC__in
#define __RPC__in_opt
#define __RPC__out
#define __RPC__in_ecount_full(n)
#define __RPC__deref_inout_opt
#define __RPC__deref_inout_opt_string
typedef unsigned short WCHAR;
typedef WCHAR OLECHAR;
typedef OLECHAR* BSTR;
typedef const WCHAR* LPCWSTR;

DEFINE_GUID(IID_IBuf, 0x01020304, 0x0506, 0x0708, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10);

typedef struct IBuf IBuf;
typedef struct IBufVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IBuf* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IBuf* This);
    ULONG(STDMETHODCALLTYPE* Release)(IBuf* This);
    HRESULT(STDMETHODCALLTYPE* Update)(IBuf* This, UINT n, _Inout_updates_(n) IBuf** items);
    HRESULT(STDMETHODCALLTYPE* Fill)(IBuf* This, UINT n, _Outptr_result_buffer_(n) IBuf** items);
    HRESULT(STDMETHODCALLTYPE* GetOne)(IBuf* This, _COM_Outptr_ IBuf** item);
    /* IDL `[in, out] BSTR*`: the caller's string goes in, so never the pure-out Bstr form. */
    HRESULT(STDMETHODCALLTYPE* Swap)(IBuf* This, _Inout_ BSTR* text);
    HRESULT(STDMETHODCALLTYPE* Take)(IBuf* This, _Out_ BSTR* text);
    /* H9.3e: MIDL `__RPC__` annotations prove parameters like their SAL forms; a sized one
       (`__RPC__in_ecount_full(n)`) or an unannotated pointer keeps the wrapper unsafe. */
    HRESULT(STDMETHODCALLTYPE* Size)(IBuf* This, __RPC__out UINT* w, __RPC__out UINT* h);
    HRESULT(STDMETHODCALLTYPE* Pick)(IBuf* This, __RPC__in_opt IBuf* other,
                                     __RPC__in_opt const GUID* vendor, __RPC__in const GUID* kind);
    HRESULT(STDMETHODCALLTYPE* Load)(IBuf* This, __RPC__in_ecount_full(n) const UINT* items,
                                     UINT n);
    HRESULT(STDMETHODCALLTYPE* Note)(IBuf* This, UINT* noted);
    /* `[in] LPCWSTR` is NUL-terminated: never a proved one-element borrow (D-C354). */
    HRESULT(STDMETHODCALLTYPE* Open)(IBuf* This, __RPC__in LPCWSTR name);
    /* MIDL `[in, out] BSTR*` (`__RPC__deref_inout_opt[_string]`): the caller string goes in. */
    HRESULT(STDMETHODCALLTYPE* Edit)(IBuf* This, __RPC__deref_inout_opt BSTR* text);
    HRESULT(STDMETHODCALLTYPE* Edit2)(IBuf* This, __RPC__deref_inout_opt_string BSTR* text);
} IBufVtbl;
struct IBuf {
    const struct IBufVtbl* lpVtbl;
};
