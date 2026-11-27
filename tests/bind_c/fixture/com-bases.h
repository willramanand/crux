/* H9.3d (D-C399): --com-implement X:Base. IDerived's vtable starts with IBase's; ITwin has the
   same shape as IBase but is unrelated, so QueryInterface must not answer its IID unless listed.
   IBase.Get's second C parameter is unnamed: its argN fallback must not reuse `arg2`. */
typedef long HRESULT;
typedef unsigned long ULONG;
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

DEFINE_GUID(IID_IBase, 0x10, 0x20, 0x30, 1, 2, 3, 4, 5, 6, 7, 8);
DEFINE_GUID(IID_ITwin, 0x11, 0x21, 0x31, 1, 2, 3, 4, 5, 6, 7, 8);
DEFINE_GUID(IID_IDerived, 0x12, 0x22, 0x32, 1, 2, 3, 4, 5, 6, 7, 8);

typedef struct IBase IBase;
typedef struct IBaseVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IBase* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IBase* This);
    ULONG(STDMETHODCALLTYPE* Release)(IBase* This);
    HRESULT(STDMETHODCALLTYPE* Get)(IBase* This, int arg2, int);
} IBaseVtbl;
struct IBase {
    const struct IBaseVtbl* lpVtbl;
};

typedef struct ITwin ITwin;
typedef struct ITwinVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(ITwin* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(ITwin* This);
    ULONG(STDMETHODCALLTYPE* Release)(ITwin* This);
    HRESULT(STDMETHODCALLTYPE* Get)(ITwin* This, int arg2, int);
} ITwinVtbl;
struct ITwin {
    const struct ITwinVtbl* lpVtbl;
};

typedef struct IDerived IDerived;
typedef struct IDerivedVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IDerived* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IDerived* This);
    ULONG(STDMETHODCALLTYPE* Release)(IDerived* This);
    HRESULT(STDMETHODCALLTYPE* Get)(IDerived* This, int arg2, int);
    HRESULT(STDMETHODCALLTYPE* Put)(IDerived* This, int value);
} IDerivedVtbl;
struct IDerived {
    const struct IDerivedVtbl* lpVtbl;
};
