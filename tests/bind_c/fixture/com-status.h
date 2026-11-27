/* RF2.d.4 (F-032, D-C386): `[[status]]` on a base interface's method covers the same slot of
   every derived interface (dxgi1_4.h IDXGISwapChain3 inherits IDXGISwapChain::Present, which
   returns DXGI_STATUS_OCCLUDED / S_FALSE-style success codes). */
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

DEFINE_GUID(IID_ISwap, 0x31323334, 0x3536, 0x3738, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40);
DEFINE_GUID(IID_ISwap3, 0x41424344, 0x4546, 0x4748, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50);
DEFINE_GUID(IID_IOther, 0x51525354, 0x5556, 0x5758, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60);

typedef struct ISwap ISwap;
typedef struct ISwapVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ISwap* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(ISwap* This);
    ULONG(STDMETHODCALLTYPE* Release)(ISwap* This);
    HRESULT(STDMETHODCALLTYPE* Present)(ISwap* This, UINT SyncInterval, UINT Flags);
    HRESULT(STDMETHODCALLTYPE* ResizeBuffers)(ISwap* This, UINT Count, UINT Width);
} ISwapVtbl;
struct ISwap {
    const struct ISwapVtbl* lpVtbl;
};

/* Derived: ISwap's slots first, then its own. */
typedef struct ISwap3 ISwap3;
typedef struct ISwap3Vtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ISwap3* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(ISwap3* This);
    ULONG(STDMETHODCALLTYPE* Release)(ISwap3* This);
    HRESULT(STDMETHODCALLTYPE* Present)(ISwap3* This, UINT SyncInterval, UINT Flags);
    HRESULT(STDMETHODCALLTYPE* ResizeBuffers)(ISwap3* This, UINT Count, UINT Width);
    HRESULT(STDMETHODCALLTYPE* Present1)(ISwap3* This, UINT SyncInterval, UINT Flags);
} ISwap3Vtbl;
struct ISwap3 {
    const struct ISwap3Vtbl* lpVtbl;
};

/* Not derived from ISwap (its slots differ): a same-named Present keeps `com::require`. */
typedef struct IOther IOther;
typedef struct IOtherVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IOther* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IOther* This);
    ULONG(STDMETHODCALLTYPE* Release)(IOther* This);
    HRESULT(STDMETHODCALLTYPE* Present)(IOther* This, UINT SyncInterval, UINT Flags);
} IOtherVtbl;
struct IOther {
    const struct IOtherVtbl* lpVtbl;
};
