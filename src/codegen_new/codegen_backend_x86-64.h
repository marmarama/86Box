#include "codegen_backend_x86-64_defs.h"

/* Raised to 262,144 (uint32_t block indices) so Win98/DOS working sets don't
   hit an artificial metadata ceiling before the executable allocator pool. */
#define BLOCK_SIZE  0x40000
#define BLOCK_MASK  0x3ffff
#define BLOCK_START 0

#define HASH_SIZE   0x40000
#define HASH_MASK   0x3ffff

#define HASH(l)     ((l) & 0x3ffff)

extern int codegen_block_limit;
#define BLOCK_MAX   codegen_block_limit

#define CODEGEN_BACKEND_HAS_MOV_IMM

extern void *codegen_rebuild_c_rout;
