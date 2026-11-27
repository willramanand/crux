/* H9.3e soundness (verifier round): shapes whose annotations understate what the callee reads
   or writes. Every wrapper here must stay `unsafe fn` unless the overlay proves it
   (com-unsound-overlay.toml). */
typedef long HRESULT;
typedef unsigned long ULONG;
typedef unsigned int UINT;
typedef unsigned long long SIZE_T;
typedef unsigned long long UINT64;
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
#define _In_
#define _In_opt_
#define _Out_
#define _Inout_
#define _COM_Outptr_
#define __RPC__in
#define __RPC__out
#define __RPC__inout
#define __RPC__deref_out_opt
#define __RPC__in_ecount_full(n)
#define __RPC__out_ecount_full(n)
typedef unsigned short WCHAR;
typedef WCHAR OLECHAR;
typedef OLECHAR* BSTR;
typedef WCHAR* LPWSTR;

/* Address-like values: an integer that is a CPU / GPU address (d3d12.h descriptor handles,
   D3D12_GPU_VIRTUAL_ADDRESS). Passing one lets the callee write anywhere. */
typedef struct HOLE_CPU_DESCRIPTOR_HANDLE {
    SIZE_T ptr;
} HOLE_CPU_DESCRIPTOR_HANDLE;
typedef UINT64 HOLE_GPU_VIRTUAL_ADDRESS;
typedef struct HOLE_BUFFER_VIEW {
    HOLE_GPU_VIRTUAL_ADDRESS BufferLocation;
    UINT SizeInBytes;
} HOLE_BUFFER_VIEW;
/* Name gives nothing away; the sole pointer-sized integer field `ptr` does. */
typedef struct HOLE_SLOT {
    SIZE_T ptr;
} HOLE_SLOT;
/* Neither name nor layout gives it away: the overlay lists it under [[address]]. */
typedef UINT64 HOLE_TOKEN;
typedef struct HOLE_POINT {
    int x;
    int y;
} HOLE_POINT;
/* F-029: an anonymous inner union / struct (RF1.e `Outer_N`) has no FieldDecl; its members taint
   the record like named fields (d3d12.h D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS). */
typedef struct HOLE_INPUTS {
    UINT Type;
    union {
        HOLE_GPU_VIRTUAL_ADDRESS InstanceDescs;
        const HOLE_POINT* const* ppGeometryDescs;
    };
} HOLE_INPUTS;
typedef struct HOLE_RANGE_DESC {
    UINT Kind;
    struct {
        HOLE_GPU_VIRTUAL_ADDRESS StartAddress;
        UINT64 SizeInBytes;
    };
} HOLE_RANGE_DESC;
typedef struct HOLE_PLAIN_DESC {
    UINT Kind;
    struct {
        UINT Width;
        UINT Height;
    };
} HOLE_PLAIN_DESC;

DEFINE_GUID(IID_IHole, 0x11121314, 0x1516, 0x1718, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20);

typedef struct IHole IHole;
typedef struct IHoleVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IHole* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IHole* This);
    ULONG(STDMETHODCALLTYPE* Release)(IHole* This);
    /* 1. MIDL-sized trailing `Y**` / `BSTR*` (wincodec.h SetColorContexts): an array, never the
       single `Com<Y>` / `Bstr` out slot. */
    HRESULT(STDMETHODCALLTYPE* SetMany)(IHole* This, UINT cCount,
                                        __RPC__in_ecount_full(cCount) IHole** items);
    HRESULT(STDMETHODCALLTYPE* Names)(IHole* This, UINT n, __RPC__out_ecount_full(n) BSTR* names);
    /* An unannotated trailing `Y**` / `BSTR*` is not known to be a single out slot. */
    HRESULT(STDMETHODCALLTYPE* Bare)(IHole* This, IHole** item);
    HRESULT(STDMETHODCALLTYPE* BareText)(IHole* This, BSTR* text);
    /* Annotated single out slots stay the safe result forms. */
    HRESULT(STDMETHODCALLTYPE* One)(IHole* This, __RPC__deref_out_opt IHole** item);
    HRESULT(STDMETHODCALLTYPE* OneText)(IHole* This, __RPC__deref_out_opt BSTR* text);
    /* 2. SAL understates an array (d3d12.h OMSetRenderTargets): a count parameter beside a
       pointer makes every pointer unproved. */
    void(STDMETHODCALLTYPE* SetTargets)(IHole* This, UINT NumTargets,
                                        _In_opt_ const HOLE_POINT* pTargets);
    void(STDMETHODCALLTYPE* SetSized)(IHole* This, _In_ const HOLE_POINT* pRects, UINT cRects);
    void(STDMETHODCALLTYPE* GetCounted)(IHole* This, UINT Count, _Out_ HOLE_POINT* pOut);
    /* The overlay's [[single]] entry proves `pTarget` one element despite `NumViews`. */
    void(STDMETHODCALLTYPE* SetOne)(IHole* This, UINT NumViews, _In_ const HOLE_POINT* pTarget);
    /* No count-like integer: the pointer stays proved. */
    void(STDMETHODCALLTYPE* SetAt)(IHole* This, UINT Index, _In_ const HOLE_POINT* pTarget);
    /* 3. Address-like values, by value or by pointer, keep the wrapper unsafe. */
    void(STDMETHODCALLTYPE* Write)(IHole* This, HOLE_CPU_DESCRIPTOR_HANDLE Dest);
    void(STDMETHODCALLTYPE* View)(IHole* This, _In_opt_ const HOLE_BUFFER_VIEW* pDesc);
    void(STDMETHODCALLTYPE* Jump)(IHole* This, HOLE_GPU_VIRTUAL_ADDRESS Where);
    void(STDMETHODCALLTYPE* Slot)(IHole* This, HOLE_SLOT Where);
    void(STDMETHODCALLTYPE* Token)(IHole* This, HOLE_TOKEN Where);
    void(STDMETHODCALLTYPE* GetHandle)(IHole* This, _Out_ HOLE_CPU_DESCRIPTOR_HANDLE* pOut);
    void(STDMETHODCALLTYPE* Prebuild)(IHole* This, _In_ const HOLE_INPUTS* pDesc);
    void(STDMETHODCALLTYPE* SetRange)(IHole* This, _In_ const HOLE_RANGE_DESC* pDesc);
    void(STDMETHODCALLTYPE* SetPlain)(IHole* This, _In_ const HOLE_PLAIN_DESC* pDesc);
    /* 4. A non-const character pointer is a string buffer in every direction. */
    HRESULT(STDMETHODCALLTYPE* Rename)(IHole* This, __RPC__inout LPWSTR name);
    HRESULT(STDMETHODCALLTYPE* Fill)(IHole* This, _Out_ WCHAR* text);
    HRESULT(STDMETHODCALLTYPE* Mark)(IHole* This, _Inout_ char* text);
    /* 5. COM aggregation (D-C362): the callee keeps the controlling outer unknown without
       AddRef (objidlbase.h IClassFactory::CreateInstance, ICallFactory::CreateCall,
       ocidl.h IClassFactory2::CreateInstanceLic), so dropping it frees what the inner object
       still calls into. Never a proved borrow, `_In_` or `_In_opt_`, whatever the spelling. */
    HRESULT(STDMETHODCALLTYPE* Make)(IHole* This, _In_opt_ IHole* pUnkOuter, REFIID riid,
                                     _COM_Outptr_ void** ppvObject);
    HRESULT(STDMETHODCALLTYPE* MakeCall)(IHole* This, REFIID riid, _In_opt_ IHole* pCtrlUnk,
                                         REFIID riid2, _COM_Outptr_ IHole** ppv);
    HRESULT(STDMETHODCALLTYPE* MakeLic)(IHole* This, _In_opt_ IHole* pUnkOuter_,
                                        _In_opt_ IHole* pUnkReserved, REFIID riid,
                                        _COM_Outptr_ void** ppvObj);
    void(STDMETHODCALLTYPE* Aggregate)(IHole* This, _In_ IHole* punkOuter);
    void(STDMETHODCALLTYPE* Control)(IHole* This, _In_ IHole* pUnkControlling);
    void(STDMETHODCALLTYPE* Controlled)(IHole* This, _In_ IHole* controllingUnknown);
    void(STDMETHODCALLTYPE* Wrap)(IHole* This, _In_opt_ IHole* OuterObject);
    void(STDMETHODCALLTYPE* WrapOuter)(IHole* This, _In_ IHole* pOuter);
    /* 6. Retention (D-C363): a callee may keep a borrowed interface pointer WITHOUT AddRef
       (d3d12.h ID3D12GraphicsCommandList::SetPipelineState / CopyResource / EndQuery: debug
       layer msg 921 when the object dies before the list closes). No header shows it, so an
       interface argument is unproved unless the overlay's [[addref]] vouches for the method
       (Advise) or the whole interface (IVouch). */
    void(STDMETHODCALLTYPE* Keep)(IHole* This, _In_ IHole* pObject);
    void(STDMETHODCALLTYPE* KeepOpt)(IHole* This, _In_opt_ IHole* pObject);
    void(STDMETHODCALLTYPE* Use)(IHole* This, _In_ IHole* pSink);
    HRESULT(STDMETHODCALLTYPE* Advise)(IHole* This, _In_ IHole* pSink, _Out_ ULONG* pCookie);
} IHoleVtbl;
struct IHole {
    const struct IHoleVtbl* lpVtbl;
};

DEFINE_GUID(IID_IVouch, 0x21222324, 0x2526, 0x2728, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30);

/* Every method vouched by one `method = "*"` entry. */
typedef struct IVouch IVouch;
typedef struct IVouchVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IVouch* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IVouch* This);
    ULONG(STDMETHODCALLTYPE* Release)(IVouch* This);
    void(STDMETHODCALLTYPE* Attach)(IVouch* This, _In_ IHole* pHole);
    void(STDMETHODCALLTYPE* AttachOpt)(IVouch* This, _In_opt_ IHole* pHole);
    /* Still an aggregation outer: [[addref]] never proves one (D-C362). */
    void(STDMETHODCALLTYPE* Outer)(IVouch* This, _In_ IHole* pUnkOuter);
} IVouchVtbl;
struct IVouch {
    const struct IVouchVtbl* lpVtbl;
};
