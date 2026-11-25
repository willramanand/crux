/* H9.6 review nit 3: a slot whose BSTR parameter maps but whose wrapper is dropped later
   (parameter names collide) leaves no `import std::os::windows::bstr` behind. */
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
typedef unsigned short WCHAR;
typedef WCHAR OLECHAR;
typedef OLECHAR* BSTR;
#define STDMETHODCALLTYPE __stdcall
#define DEFINE_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) extern const GUID name

DEFINE_GUID(IID_IDrop, 0x01020304, 0x0506, 0x0708, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x11);

typedef struct IDrop IDrop;
typedef struct IDropVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IDrop* This, REFIID riid, void** ppvObject);
    ULONG(STDMETHODCALLTYPE* AddRef)(IDrop* This);
    ULONG(STDMETHODCALLTYPE* Release)(IDrop* This);
    HRESULT(STDMETHODCALLTYPE* Mixed)(IDrop* This, BSTR text, int a3, int com_x);
} IDropVtbl;
struct IDrop {
    const struct IDropVtbl* lpVtbl;
};
