/* H9.3a SAL fixture (native-interop.md "Binding overlays"): annotations as the Windows SDK's
   sal.h spells them, defined empty here like sal.h does outside /analyze. */
#define _In_
#define _In_opt_
#define _Out_
#define _Inout_
#define _In_reads_(n)
#define _In_reads_bytes_(n)
#define _Out_writes_(n)
#define _COM_Outptr_
#define _Ret_maybenull_

typedef struct SalBlob {
    unsigned count;
} SalBlob;

int sal_sum(_In_reads_(count) const int* values, unsigned count);
void sal_fill(_Out_writes_(capacity) int* out, unsigned capacity, _In_opt_ const char* label);
int sal_copy(_In_reads_bytes_(size) const void* data, unsigned size, _Out_ int* written);
int sal_blob(_In_ const SalBlob* blob, _In_reads_(blob->count) const int* items);
/* N27: the length names no parameter: contract unknown, raw declaration only. */
int sal_bad(_In_reads_(length) const int* values, unsigned count);
_Ret_maybenull_ const char* sal_name(_In_ const SalBlob* blob);
/* N29: the overlay says nonnull, the header says optional (E0803 with sal-conflict.toml). */
void sal_label(_In_opt_ const char* label);
int sal_plain(int* p, unsigned n);
