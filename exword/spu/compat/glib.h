#ifndef SPU_GLIB_ABI_H
#define SPU_GLIB_ABI_H
#include <stdint.h>
typedef struct { unsigned char *data; unsigned int len; } GByteArray;
typedef struct { char *data; unsigned int len; } GArray;
GByteArray *g_byte_array_new(void);
GByteArray *g_byte_array_append(GByteArray *, const unsigned char *, unsigned int);
GByteArray *g_byte_array_set_size(GByteArray *, unsigned int);
void g_byte_array_unref(GByteArray *);
#endif
