#define _GNU_SOURCE
#include <assert.h>
#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>
#include <limits.h>
#include <link.h>
#include "relf.h"
#include "librunt_private.h"
#include "dso-meta.h"

static _Bool trying_to_initialize;
static _Bool initialized;
void __runt_symbols_init(void) __attribute__((constructor(102)));
void __runt_symbols_init(void)
{
	if (!initialized && !trying_to_initialize)
	{
		trying_to_initialize = 1;
		/* Initialize what we depend on. */
		__runt_segments_init();
		__runt_sections_init();
		initialized = 1;
		trying_to_initialize = 0;
	}
}

/* FIXME: get rid of this cache. Integrate the dladdr cache into the usual memrange cache
 * and/or the new static file/symbol alloc metadata. That means this code can probably
 * move back to liballocs. Also we should change the name from dladdr_with_cache...
 * the main utility of this function is that it returns the struct directly, so can be
 * called from a debugger. */
#ifndef DLADDR_CACHE_SIZE
#define DLADDR_CACHE_SIZE 16
#endif
/* version is odd while the entry is being written; others then skip it, and never wait. */
struct dladdr_cache_rec { unsigned version; unsigned generation; const void *addr; Dl_info info; };
static struct dladdr_cache_rec dladdr_cache[DLADDR_CACHE_SIZE];
static unsigned dladdr_cache_next_free;
static unsigned dladdr_cache_generation; /* goes up when something is unloaded; older entries don't count */
static unsigned dladdr_cache_ncloses; /* dlcloses running now; until they end, no entry counts */

static void cache_dladdr(const void *addr, Dl_info info, unsigned generation)
{
	/* If nothing is there, a library may be loaded there later. */
	if (!info.dli_fname) return;
	unsigned i = __atomic_load_n(&dladdr_cache_next_free, __ATOMIC_RELAXED);
	__atomic_store_n(&dladdr_cache_next_free, (i + 1) % DLADDR_CACHE_SIZE, __ATOMIC_RELAXED);
	if (i + 1 == DLADDR_CACHE_SIZE) debug_printf(5, "dladdr cache wrapped around\n");
	struct dladdr_cache_rec *rec = &dladdr_cache[i];
	unsigned version = __atomic_load_n(&rec->version, __ATOMIC_RELAXED);
	if (version % 2 || !__atomic_compare_exchange_n(&rec->version, &version, version + 1,
		0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	rec->generation = generation;
	rec->addr = addr;
	rec->info = info;
	__atomic_store_n(&rec->version, version + 2, __ATOMIC_RELEASE);
}

static int get_subs_cb(struct dl_phdr_info *info, size_t size, void *subs)
{
	*(unsigned long long *) subs = info->dlpi_subs;
	return 1;
}
unsigned long long __runt_symbols_notify_dlclose_begin(void)
{
	unsigned long long subs = 0;
	__atomic_fetch_add(&dladdr_cache_ncloses, 1, __ATOMIC_SEQ_CST);
	dl_iterate_phdr(get_subs_cb, &subs);
	return subs;
}
void __runt_symbols_notify_dlclose_end(unsigned long long subs_before)
{
	unsigned long long subs = 0;
	dl_iterate_phdr(get_subs_cb, &subs);
	if (subs != subs_before) __atomic_fetch_add(&dladdr_cache_generation, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_sub(&dladdr_cache_ncloses, 1, __ATOMIC_SEQ_CST);
}

Dl_info dladdr_with_cache(const void *addr); // __attribute__((visibility("protected")));
Dl_info dladdr_with_cache(const void *addr)
{
	unsigned generation = __atomic_load_n(&dladdr_cache_generation, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < DLADDR_CACHE_SIZE; ++i)
	{
		struct dladdr_cache_rec *rec = &dladdr_cache[i];
		unsigned version = __atomic_load_n(&rec->version, __ATOMIC_ACQUIRE);
		if (version % 2 == 0 && rec->addr && rec->addr == addr)
		{
			Dl_info found = rec->info;
			unsigned found_generation = rec->generation;
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (__atomic_load_n(&dladdr_cache_ncloses, __ATOMIC_SEQ_CST)
				|| __atomic_load_n(&dladdr_cache_generation, __ATOMIC_SEQ_CST) != found_generation
				|| __atomic_load_n(&rec->version, __ATOMIC_RELAXED) != version) continue;
			/* This entry is useful, so maximise #misses before we recycle it. */
			__atomic_store_n(&dladdr_cache_next_free, (i + 1) % DLADDR_CACHE_SIZE, __ATOMIC_RELAXED);
			return found;
		}
	}
	Dl_info info;
	int ret = dladdr(addr, &info);
	assert(ret != 0);

	/* always cache the dladdr result */
	cache_dladdr(addr, info, generation);
	return info;
}

Dl_info fake_dladdr_with_cache(const void *addr)
{
	/* We are like dladdr but we don't run the underlying dladdr function.
	 * Instead we use librunt's own metadata.
	 * We share a cache with dladdr_with_cache.
	 *
	 * One benefit of this function, over ordinary dladdr(), is that it guarantees
	 * not to call malloc. */

	unsigned generation = __atomic_load_n(&dladdr_cache_generation, __ATOMIC_SEQ_CST);
	struct file_metadata *fm = __runt_files_metadata_by_addr((void*) addr);
	Dl_info info;
	bzero(&info, sizeof info);
	if (fm)
	{
		info.dli_fname = fm->filename;
		info.dli_fbase = (void*) fm->l->l_addr;
		/* We just do a linear search for a containing symbol. */
		ElfW(Sym) *found = NULL;
#define LINEAR_LOOKUP_IN_SYMTAB(symtab, symtab_shidx, strtab) \
			found = symbol_lookup_linear_by_vaddr_contained( \
				(symtab), \
				(symtab) + fm->shdrs[(symtab_shidx)].sh_size / fm->shdrs[(symtab_shidx)].sh_entsize, \
				(uintptr_t) addr - fm->l->l_addr); \
			if (found) \
			{ \
				info.dli_sname = (void*)(&(strtab)[found->st_name]); \
				info.dli_saddr = (void*)(info.dli_fbase + found->st_value); \
			}

		if (fm->dynsym && fm->shdrs && fm->dynsymndx)
		{
			LINEAR_LOOKUP_IN_SYMTAB(fm->dynsym, fm->dynsymndx, fm->dynstr)
		}
		if (!found && fm->symtab && fm->shdrs && fm->symtabndx)
		{
			LINEAR_LOOKUP_IN_SYMTAB(fm->symtab, fm->symtabndx, fm->strtab)
		}
	}
	cache_dladdr(addr, info, generation);
	return info;
}
