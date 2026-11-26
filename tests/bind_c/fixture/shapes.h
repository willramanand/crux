/* crux bind-c R6a.9a fixture: functions, C scalars, structs, typedefs, pointers. */
#ifndef SHAPES_H
#define SHAPES_H

#include "shapes_types.h"

typedef unsigned long long size_t;

/* pointer typedef: nullable in signatures (D-C251); `u8` is a Crux built-in name -> `u8_` */
typedef void* shapes_handle;
typedef unsigned char u8;

struct Point {
    int x;
    int y;
};

typedef struct {
    double width;
    double height;
} Size;

typedef struct Rect Rect;
struct Rect {
    struct Point origin;
    Size size;
    unsigned char tag[4];
};

struct Node {
    struct Node* next;
    shape_id id;
};

int shapes_add(int a, int b);
long long shapes_scale(long long value, short by);
struct Point shapes_point(int x, int y);
double shapes_area(Rect r);
size_t shapes_length(const char* text);
shape_id shapes_count(const struct Node* head);
void shapes_fill(int* out, size_t count, int value);
void* shapes_identity(void* p);
shapes_handle shapes_reopen(shapes_handle handle);
u8 shapes_byte(u8 value);
_Bool shapes_flag(unsigned int bits, signed char shift);
float shapes_half(float value);

/* keyword clash: Crux `type` -> `type_` with @link::name("type") */
int type(int match);

/* R6a.9b: enums, unions, opaque types, fn pointers, macros, record arrays, bit-fields, handles */
enum Color { RED, GREEN, BLUE = 7 };
typedef enum { SIGN_NEG = -2, SIGN_ZERO = 0 } Sign;
typedef enum Mode { MODE_A = 1, MODE_B = 0x7fffffff } Mode;
enum { SHAPES_ANON_ONE = 1, SHAPES_ANON_TWO = 2 };
union Number {
    int i;
    float f;
    unsigned char bytes[8];
};
struct Flags {
    unsigned a : 1;
    unsigned b : 3;
    unsigned long long c : 40;
    unsigned char d;
};
struct Polygon {
    struct Point points[3];
    union Number weights[2];
    enum Color color;
};
typedef int (*shapes_callback)(int);
struct Visitor {
    shapes_callback visit;
    void (*done)(void* context);
    void* context;
};
struct Tally;
typedef struct ShapesDevice_T* ShapesDevice;
#define VK_DEFINE_NON_DISPATCHABLE_HANDLE(object) typedef struct object##_T* object;
VK_DEFINE_NON_DISPATCHABLE_HANDLE(ShapesBuffer)

#define SHAPES_MAX 64
#define SHAPES_NEG (-3)
#define SHAPES_MASK (1u << 31)
#define SHAPES_BIG 0x100000000ULL
#define SHAPES_WHOLE (~0ULL)
#define SHAPES_ULONG 7UL
#define SHAPES_LONG (-7L)
#define SHAPES_SCALE 2.5
#define SHAPES_THIRD 0.25f
#define SHAPES_MIX (SHAPES_MAX + 1)
#define SHAPES_NAME "shapes"
#define SHAPES_SQUARE(x) ((x) * (x))
#define SHAPES_TYPE int

enum Color shapes_next_color(enum Color color);
Sign shapes_sign(int value);
union Number shapes_number(int value);
unsigned long long shapes_flags_sum(struct Flags flags);
int shapes_count_lists(int n, struct Tally* const* lists);
int shapes_count_array(int n, struct Tally* const lists[]);
int shapes_polygon_sum(const struct Polygon* polygon);
int shapes_apply(shapes_callback callback, int value);
int shapes_visit(const struct Visitor* visitor, int value);
shapes_callback shapes_doubler(void);
struct Tally* shapes_tally_new(void);
void shapes_tally_add(struct Tally* tally, int value);
int shapes_tally_get(const struct Tally* tally);
void shapes_tally_free(struct Tally* tally);
ShapesDevice shapes_device_open(int id);
int shapes_device_id(ShapesDevice device);
ShapesBuffer shapes_buffer(unsigned long long id);
unsigned long long shapes_buffer_id(ShapesBuffer buffer);

/* R6a.9c fix: _Nonnull / _Nullable reach the manifest (typedef, field, param, result) */
typedef int* _Nonnull shapes_nn_ptr;
struct Slot {
    int* _Nullable maybe;
    int* _Nonnull always;
    int* plain;
};
int shapes_nn(int* _Nonnull a, int* _Nullable b, int* c);
int* _Nonnull shapes_nn_result(shapes_nn_ptr p);

/* R6a.9c fix 2: a calling-convention attribute is an attributed type to libclang */
int __cdecl shapes_cdecl(int a);
#if defined(_WIN32)
int __attribute__((ms_abi)) shapes_ms_abi(int a);
#else
int __attribute__((sysv_abi)) shapes_sysv_abi(int a);
#endif
int __attribute__((preserve_most)) shapes_other_convention(int a);
/* H6.1: the other x86-64 convention binds under its Crux ABI name (functions + pointers) */
#if defined(_WIN32)
int __attribute__((sysv_abi)) shapes_foreign_abi(int a);
typedef int(__attribute__((sysv_abi)) * shapes_foreign_cb)(int a);
#else
int __attribute__((ms_abi)) shapes_foreign_abi(int a);
typedef int(__attribute__((ms_abi)) * shapes_foreign_cb)(int a);
#endif
int shapes_take_foreign_cb(shapes_foreign_cb cb);

/* RF1.e: a field of an unnamed record type binds it as `Big_inner` */
struct Big {
    struct {
        int a;
    } inner;
};
/* skipped, listed in the report */
static int shapes_private(void) {
    return 1;
}
int shapes_printf(const char* format, ...);
struct Padded {
    unsigned a : 3;
    unsigned : 5;
};
long double shapes_wide(void);
extern int shapes_global;

#endif
