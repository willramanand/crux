/* A COM-mode header that names GUID / IID but declares no interface: the output still uses
   com::Guid, so it must import std::os::windows::com. */
typedef struct _GUID {
    unsigned long Data1;
    unsigned short Data2;
    unsigned short Data3;
    unsigned char Data4[8];
} GUID;
typedef GUID IID;
typedef const IID* REFIID;
int use_iid(REFIID id);
