/* Match the compiler's C ABI (sh3eb-elf may prepend an underscore).
 * Keep the assembly entry point _start independent of C symbol mangling. */
#define EXW_JOIN_RAW(a, b) a ## b
#define EXW_JOIN(a, b) EXW_JOIN_RAW(a, b)
#define EXW_CSYM(name) EXW_JOIN(__USER_LABEL_PREFIX__, name)

