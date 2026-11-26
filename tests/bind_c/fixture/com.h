/* H9.3b `bind-c --com` fixture: a CINTERFACE-style COM declaration (the shape MIDL writes for
   C), self-contained (no SDK headers). tests/bind_c/test_bind_com.py implements it in C++ with
   virtual methods (the real MSVC member ABI) and calls it through the generated wrappers. */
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
/* H9.3e: SAL `_Out_` on a pointer-free pointee proves the parameter (`&mut c_int`). */
#define _Out_
/* D-C358: a trailing result slot (`Com<Y>`, `Com<U>`, `Bstr`) is proved only under a
   single-element out annotation. */
#define _COM_Outptr_

DEFINE_GUID(IID_ICounter, 0x11223344, 0x5566, 0x7788, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
            0x08);
/* A second, different definition of one name: the IID is dropped, never guessed. */
DEFINE_GUID(IID_IOrphan, 0x1, 0x2, 0x3, 0, 0, 0, 0, 0, 0, 0, 1);
DEFINE_GUID(IID_IOrphan, 0x1, 0x2, 0x3, 0, 0, 0, 0, 0, 0, 0, 2);

/* 8 bytes: a C function returns it in RAX, a member function through a hidden pointer. */
typedef struct Pair {
    int x;
    int y;
} Pair;

/* 56 bytes, like D3D12_RESOURCE_DESC. */
typedef struct Desc {
    unsigned long long a;
    unsigned int b;
    unsigned int c;
    unsigned long long d[5];
} Desc;

/* A free function: the typo overlay misspells its parameter. */
int com_poke(int* value);

typedef struct ICounter ICounter;

typedef struct ICounterVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ICounter* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(ICounter* This);
    ULONG(STDMETHODCALLTYPE* Release)(ICounter* This);
    HRESULT(STDMETHODCALLTYPE* Add)(ICounter* This, int n, _Out_ int* total);
    HRESULT(STDMETHODCALLTYPE* Poll)(ICounter* This);
    Pair(STDMETHODCALLTYPE* GetPair)(ICounter* This, int scale);
    /* The SDK's explicit form for C on _WIN32 (d3d12.h GetDesc). */
    Desc*(STDMETHODCALLTYPE* GetDesc)(ICounter* This, Desc* RetVal);
    UINT(STDMETHODCALLTYPE* Count)(ICounter* This);
    void(STDMETHODCALLTYPE* Reset)(ICounter* This);
    HRESULT(STDMETHODCALLTYPE* Clone)(ICounter* This, _COM_Outptr_ ICounter** ppCounter);
    HRESULT(STDMETHODCALLTYPE* Query)(ICounter* This, int tag, REFIID riid,
                                      _COM_Outptr_ void** ppv);
} ICounterVtbl;

struct ICounter {
    const struct ICounterVtbl* lpVtbl;
};

typedef struct IOrphan IOrphan;

typedef struct IOrphanVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IOrphan* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IOrphan* This);
    ULONG(STDMETHODCALLTYPE* Release)(IOrphan* This);
} IOrphanVtbl;

struct IOrphan {
    const struct IOrphanVtbl* lpVtbl;
};

/* MIDL headers (wincodec.h) give most IIDs only in their C++ section: the raw text is scanned.
   IMidl's is well formed; IBadHex's has a non-hex digit and IShort's is one digit short, so
   both stay without an IID. */
#if defined(__cplusplus) && !defined(CINTERFACE)
MIDL_INTERFACE("a1b2c3d4-e5f6-0718-293a-4b5c6d7e8f90")
IMidl : public IUnknown{};
MIDL_INTERFACE("a1b2c3d4-e5f6-0718-293a-4b5c6d7e8fzz")
IBadHex : public IUnknown{};
MIDL_INTERFACE("a1b2c3d4-e5f6-0718-293a-4b5c6d7e8f9")
IShort : public IUnknown{};
#endif

/* An unnamed bit-field is not bound, so a slot taking Split by value cannot be typed: it stays a
   layout-only `void*?` and the interface (with its later slots) is still bound. */
typedef struct Split {
    unsigned int whole : 4;
    unsigned int : 4;
} Split;

/* RF1.e: D3D12_RESOURCE_BARRIER shape: an anonymous union member binds as `Barrier_0`, so a
   slot taking `const Barrier*` is typed (it was widened to an untyped pointer). */
typedef struct TransitionB {
    void* pResource;
    UINT Subresource;
    int StateBefore;
    int StateAfter;
} TransitionB;
typedef struct AliasingB {
    void* pBefore;
    void* pAfter;
} AliasingB;
typedef struct Barrier {
    int Type;
    int Flags;
    union {
        TransitionB Transition;
        AliasingB Aliasing;
    };
} Barrier;

typedef struct IMidl IMidl;
typedef struct IMidlVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IMidl* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IMidl* This);
    ULONG(STDMETHODCALLTYPE* Release)(IMidl* This);
    HRESULT(STDMETHODCALLTYPE* Take)(IMidl* This, Split value);
    UINT(STDMETHODCALLTYPE* After)(IMidl* This);
    /* By pointer it stays callable: the slot and wrapper take an untyped pointer. */
    HRESULT(STDMETHODCALLTYPE* Peek)(IMidl* This, const Split* value);
    void(STDMETHODCALLTYPE* ResourceBarrier)(IMidl* This, UINT n, const Barrier* barriers);
} IMidlVtbl;
struct IMidl {
    const struct IMidlVtbl* lpVtbl;
};

typedef struct IBadHex IBadHex;
typedef struct IBadHexVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IBadHex* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IBadHex* This);
    ULONG(STDMETHODCALLTYPE* Release)(IBadHex* This);
} IBadHexVtbl;
struct IBadHex {
    const struct IBadHexVtbl* lpVtbl;
};

typedef struct IShort IShort;
typedef struct IShortVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IShort* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IShort* This);
    ULONG(STDMETHODCALLTYPE* Release)(IShort* This);
} IShortVtbl;
struct IShort {
    const struct IShortVtbl* lpVtbl;
};

/* SAL on slots (sal.h spelling, defined empty): a sized out-array `_Out_writes_(n) Y**` is not
   the single out slot of a `Com<Y>` wrapper (the callee writes n pointers), so GetMany keeps raw
   parameters; `_COM_Outptr_` GetOne is typed. */
#define _Out_writes_(n)
#define _COM_Outptr_
DEFINE_GUID(IID_ISized, 0x55667788, 0x99aa, 0xbbcc, 0x0f, 0x0e, 0x0d, 0x0c, 0x0b, 0x0a, 0x09, 0x08);

typedef struct ISized ISized;
typedef struct ISizedVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ISized* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(ISized* This);
    ULONG(STDMETHODCALLTYPE* Release)(ISized* This);
    HRESULT(STDMETHODCALLTYPE* GetMany)(ISized* This, UINT n, _Out_writes_(n) ISized** items);
    HRESULT(STDMETHODCALLTYPE* GetOne)(ISized* This, _COM_Outptr_ ISized** item);
} ISizedVtbl;
struct ISized {
    const struct ISizedVtbl* lpVtbl;
};

/* BSTR (wtypes.h spelling): an [in] BSTR is a caller-owned borrow (`&bstr::Bstr`), a trailing
   BSTR* (or LPBSTR) of an HRESULT method is callee-allocated and returned as a `bstr::Bstr`. */
typedef unsigned short WCHAR; /* C mode: the SDK's wchar_t is unsigned short */
typedef WCHAR OLECHAR;
typedef OLECHAR* BSTR;
typedef BSTR* LPBSTR;
DEFINE_GUID(IID_IText, 0x99aabbcc, 0xddee, 0xff00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80);

typedef struct IText IText;
typedef struct ITextVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IText* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IText* This);
    ULONG(STDMETHODCALLTYPE* Release)(IText* This);
    /* out = a fresh copy of in (embedded NULs kept); null in -> null out; "fail" -> E_FAIL. */
    HRESULT(STDMETHODCALLTYPE* Echo)(IText* This, BSTR in, _Out_ BSTR* out);
    /* The callee's SysStringLen of value. */
    UINT(STDMETHODCALLTYPE* Length)(IText* This, BSTR value);
    HRESULT(STDMETHODCALLTYPE* Name)(IText* This, _Out_ LPBSTR name);
} ITextVtbl;
struct IText {
    const struct ITextVtbl* lpVtbl;
};
