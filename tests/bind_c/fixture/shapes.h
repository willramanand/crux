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

/* skipped by 9a, listed in the report */
static int shapes_private(void) {
    return 1;
}
int shapes_printf(const char* format, ...);
enum Color { RED, GREEN };
union Number {
    int i;
    float f;
};
struct Big {
    struct {
        int a;
    } inner;
};
struct Flags {
    unsigned a : 1;
    unsigned b : 3;
};
typedef void (*shapes_callback)(int);
long double shapes_wide(void);

#endif
