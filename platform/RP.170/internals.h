/**
 * Camera internals for RP 1.7.0
 */

/** This camera has a DIGIC VIII chip */
#define CONFIG_DIGIC_VIII

/** Digic 8 does not have bitmap font in ROM, try to load it from card **/
#define CONFIG_NO_BFNT

/** disable SRM for now
 * in current state SRM_AllocateMemoryResourceFor1stJob makes camera crash
 * even if just one buffer is requested.
 */
#define CONFIG_MEMORY_SRM_NOT_WORKING

/* has LV */
#define CONFIG_LIVEVIEW

/* hooking EFV_STATE ends with EvfCap crashes, requires investigation */
//#define CONFIG_STATE_OBJECT_HOOKS

/** Large total memory, leading to unusual memory mapping,
 * CACHEABLE / UNCACHEABLE changes
 */
#define CONFIG_MEM_2GB

#define CONFIG_MALLOC_STRUCT_V2

#define CONFIG_TASK_STRUCT_V2_SMP
#define CONFIG_TASK_ATTR_STRUCT_V5

/** Cam has MMU. Only builds mmu_utils.c, used by reclimit_rp.c (small ROM -> RAM remap at runtime).
 * CONFIG_MMU_REMAP (patch_mmu.c) stays off: on the EOS R its bss reservation starved Canon's heap (Err 70). */
#define CONFIG_MMU
