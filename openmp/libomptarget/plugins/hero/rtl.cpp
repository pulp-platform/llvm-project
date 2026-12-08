//===----RTLs/hero/rtl.cpp - Target RTLs Implementation ----------- C++ -*-===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is dual licensed under the MIT and the University of Illinois Open
// Source Licenses. See LICENSE.txt for details.
//
//===----------------------------------------------------------------------===//
//
// libomptarget RTL for HERO devices, on top of libhero.
//
// Two OpenMP devices share the same accelerator:
// - 0 (HERODEV_SVM): data is shared, target pointers are host pointers
// - 1 (HERODEV_MEMCPY): data is copied to and from the device L2
//
//===----------------------------------------------------------------------===//

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <gelf.h>

#ifdef PREM_MODE
#include <prem/cmuxif.h>
#include <prem/vote.h>
#endif

#ifndef TARGET_NAME
#define TARGET_NAME HERO_DEV
#endif
#define DEBUG_PREFIX "Target " GETNAME(TARGET_NAME) " RTL"

#include "Debug.h"
#include "omptarget.h"
#include "omptargetplugin.h"

extern "C" {
#include "libhero/host/hero_api.h"
}

static HeroDev hero_dev;
static HeroDev *hd = &hero_dev;
static std::mutex init_mutex;
static bool initialized = false;
// Echoed by the device in the results of a call
static uint16_t hero_job_id;

// Device L2 allocations, indexed by device address
struct L2Alloc {
  char *host; // host virtual address
  size_t size;
};
static std::map<uintptr_t, L2Alloc> l2_allocs;

#ifdef PREM_MODE
voteopts_t voteopts;
// address of channel in our address space; can be written to in this process
volatile channel_t *channel_virt;
// address of the pointer in the physical address space, can be written to by HERO device
void *channel_phys;
#endif

// Host address of a device L2 address, anywhere inside an allocation
static char *l2_host_ptr(const void *tgt_ptr, size_t size) {
  uintptr_t addr = (uintptr_t)tgt_ptr;
  auto it = l2_allocs.upper_bound(addr);
  if (it != l2_allocs.begin()) {
    --it;
    if (addr + size <= it->first + it->second.size)
      return it->second.host + (addr - it->first);
  }
  REPORT("No device allocation holds " DPxMOD " (size %zu)\n", DPxPTR(tgt_ptr),
         size);
  return nullptr;
}

static int init_hero_device() {
  hero_add_timestamp("device_init", __func__, 0);
  int err = hero_dev_mmap(hd);
  if (err)
    return err;
  hero_dev_reset(hd, 0x1);
  return hero_dev_init(hd);
}

bool satisfy_requested_symbols(
    __tgt_device_image *image,
    std::map<std::string, __tgt_offload_entry> &syms) {
  size_t NumEntries = (size_t)(image->EntriesEnd - image->EntriesBegin);
  DP("Expecting to have %zd entries defined.\n", NumEntries);

  __tgt_offload_entry *HostBegin = image->EntriesBegin;
  __tgt_offload_entry *HostEnd = image->EntriesEnd;

  // 1. Find all host entries that need to be found on device
  for (__tgt_offload_entry *e = HostBegin; e != HostEnd; ++e) {
    if (!e->addr) {
      DP("Invalid binary: host entry '<null>' (size = %zd)...\n", e->size);
      return false;
    }

    DP("entry to resolve: %s\n", e->name);
    syms[e->name] = *e;
  }

  // 2. Search symbols in device elf for entries

  // Is the library version incompatible with the header file?
  if (elf_version(EV_CURRENT) == EV_NONE) {
    DP("Incompatible ELF library!\n");
    return false;
  }

  // Obtain elf handler
  size_t ImageSize = (size_t)image->ImageEnd - (size_t)image->ImageStart;
  Elf *e = elf_memory((char *)image->ImageStart, ImageSize);
  if (!e) {
    DP("Unable to get ELF handle: %s!\n", elf_errmsg(-1));
    return false;
  }

  if (elf_kind(e) != ELF_K_ELF) {
    DP("Invalid ELF kind!\n");
    elf_end(e);
    return false;
  }

  // Find the section containing the OMP symbols
  size_t shstrndx;
  if (elf_getshdrstrndx(e, &shstrndx)) {
    DP("Unable to get ELF strings index!\n");
    elf_end(e);
    return false;
  }

  Elf_Scn *section = 0;
  GElf_Shdr shdr;
  bool sec_found = false;
  while ((section = elf_nextscn(e, section))) {
    gelf_getshdr(section, &shdr);

    if (shdr.sh_type == SHT_SYMTAB) {
      sec_found = true;
      break;
    }
  }

  if (!sec_found) {
    DP("Symbols section not found\n");
    elf_end(e);
    return false;
  }

  // 3. Satisfy symbols, read function address
  Elf_Data *data = elf_getdata(section, NULL);
  int count = shdr.sh_size / shdr.sh_entsize;

  for (int i = 0; i < count; i++) {
    GElf_Sym sym;
    gelf_getsym(data, i, &sym);

    char *name = elf_strptr(e, shdr.sh_link, sym.st_name);
    // printf("Symbol \"%s\" at " DPxMOD "\n", name, DPxPTR(sym.st_value),
    // shdr.sh_offset);
    if (syms.find(name) != syms.end()) {
      DP("found %s at " DPxMOD " 0x%016x, 0x%016x\n", name,
         DPxPTR((void *)sym.st_value), shdr.sh_offset, shdr.sh_addr);
      // symbol value is the function address
      syms[name].addr = (void *)sym.st_value;
    }
  }

  elf_end(e);

  for (std::map<std::string, __tgt_offload_entry>::iterator it = syms.begin();
       it != syms.end(); ++it) {
    if (it->second.addr == NULL) {
      DP("failed to resolve symbol: %s", it->first.c_str());
      return false;
    }
  }

  return true;
}

bool map_to_mem(__tgt_device_image *image, void **target, size_t *size) {
  size_t ImageSize = (size_t)image->ImageEnd - (size_t)image->ImageStart;
  Elf *e = elf_memory((char *)image->ImageStart, ImageSize);
  if (!e) {
    DP("Unable to get ELF handle: %s!\n", elf_errmsg(-1));
    elf_end(e);
    return false;
  }

  size_t phdrnum;
  int err = elf_getphdrnum(e, &phdrnum);
  if (err) {
    DP("Failed to read number of physical section headers\n");
    elf_end(e);
    return false;
  }

  struct MemTarget {
    HeroSubDev *dev;
    size_t paddr;
    const char *name;
  };

  // Todo dynamic
  MemTarget devs[] = {
      {&hd->local_mems[0], hd->local_mems[0].p_addr, hd->local_mems[0].alias},
      {&hd->global_mems[0], hd->global_mems[0].p_addr, hd->global_mems[0].alias},
  };
  size_t dev_count = sizeof(devs) / sizeof(devs[0]);

  for (size_t j = 0; j < dev_count; j++) {
    size_t dev_lo = devs[j].paddr;
    size_t dev_hi = dev_lo + devs[j].dev->size;

    DP("Device %s: [" DPxMOD ", " DPxMOD "]\n", devs[j].name, DPxPTR(dev_lo),
       DPxPTR(dev_hi));
  }

  bool wrote_segment = false;

  Elf32_Phdr *hdr = elf32_getphdr(e);
  for (size_t i = 0; i < phdrnum; i++, hdr++) {
    size_t sc_lo = hdr->p_vaddr;
    size_t sc_hi = hdr->p_vaddr + hdr->p_memsz;

    // section does not reside in memory during runtime
    if (hdr->p_type != PT_LOAD) {
      DP("skipping ELF segment [" DPxMOD ", " DPxMOD "]\n", DPxPTR(sc_lo),
         DPxPTR(sc_hi));
      continue;
    }

    if (sc_lo == 0x80000000) {
      DP("skipping ELF segment [" DPxMOD ", " DPxMOD "] because it is L3", DPxPTR(sc_lo),
         DPxPTR(sc_hi));
      continue;
    }

    DP("writing ELF segment [" DPxMOD ", " DPxMOD "]\n", DPxPTR(sc_lo),
       DPxPTR(sc_hi));

    bool found = false;
    for (size_t j = 0; j < dev_count; j++) {
      MemTarget &tgt = devs[j];

      size_t dev_lo = tgt.paddr;
      size_t dev_hi = dev_lo + tgt.dev->size;

      if (sc_lo >= dev_lo && sc_hi <= dev_hi) {
        DP("to device %s\n", tgt.name);
        size_t dev_offset = sc_lo - dev_lo;
        uint32_t *dev_mapping =
            (uint32_t *)((uint64_t)tgt.dev->v_addr + dev_offset);

        // FIXME: use of memset/memcpy lead to unaligned accesses
        assert((hdr->p_filesz % 4) == 0);
        for (size_t i = 0; i < hdr->p_filesz / 4; ++i) {
          *(dev_mapping + i) =
              *(((uint32_t *)(image->ImageStart + hdr->p_offset)) + i);
        }
        // Zero the rest of the segment (.bss): the device runtime relies on
        // zero-initialized globals (it was filled with an address pattern)
        for (size_t i = hdr->p_filesz / 4; i < (hdr->p_memsz + 3) / 4; ++i) {
          *(dev_mapping + i) = 0;
        }
        // memset(dev_mapping, 0, 0x100);
        // memcpy(dev_mapping,
        //      image->ImageStart + hdr->p_offset, hdr->p_filesz);
        DP("*** wrote %d bytes, zeroed %d bytes\n", hdr->p_filesz,
           hdr->p_memsz - hdr->p_filesz);
        found = true;
        wrote_segment = true;
      }
    }

    if (!found) {
      DP("can't find out where to put section\n");
      elf_end(e);
      return false;
    }
  }

  if (!wrote_segment) {
    DP("did not find a writable ELF segment\n");
  }

  elf_end(e);
  return wrote_segment;
}

#ifdef __cplusplus
extern "C" {
#endif

int32_t __tgt_rtl_is_valid_binary(__tgt_device_image *image) {
  DP("__tgt_rtl_is_valid_binary(" DPxMOD ") = 1\n", DPxPTR(image));
  // elf_check_machine(image, 243);
  return 1;
}

int32_t __tgt_rtl_number_of_devices() { return 2; }

int32_t __tgt_rtl_init_device(int32_t device_id) {
  DP("__tgt_rtl_init_device(%d)\n", device_id);
  if (device_id != HERODEV_SVM && device_id != HERODEV_MEMCPY)
    return OFFLOAD_FAIL;

  std::lock_guard<std::mutex> lock(init_mutex);
  if (!initialized) {
    if (init_hero_device())
      return OFFLOAD_FAIL;
    initialized = true;
  }
  return OFFLOAD_SUCCESS;
}

// Optional symbol used to de-init the device
int32_t __tgt_rtl_unregister_lib(__tgt_bin_desc *Desc) {
  DP("__tgt_rtl_unregister_lib\n");
  if (initialized) {
    hero_dev_munmap(hd);
    initialized = false;
  }
  return OFFLOAD_SUCCESS;
}

__tgt_target_table *__tgt_rtl_load_binary(int32_t device_id,
                                          __tgt_device_image *image) {
  DP("__tgt_rtl_load_binary(%d, " DPxMOD ")\n", device_id,
     DPxPTR(image->ImageStart));

  std::map<std::string, __tgt_offload_entry> syms;
  if (!satisfy_requested_symbols(image, syms)) {
    DP("failed to satisfy requested OpenMP symbols\n");
    return NULL;
  }

  void *image_start;
  size_t image_size;
  if (!map_to_mem(image, &image_start, &image_size))
    return NULL;
  hero_dev_exe_start(hd);

#ifdef PREM_MODE
  // init channel
  channel_virt = (volatile channel_t *)hero_dev_l3_malloc(
      hd, sizeof(channel_t), (uintptr_t *)&channel_phys);
  voteopts = init_channel(channel_virt);
#endif

  // create target table
  __tgt_target_table *table = new __tgt_target_table(); // memory leak
  std::vector<__tgt_offload_entry> *sym_vec =
      new std::vector<__tgt_offload_entry>(); // memory leak
  sym_vec->reserve(syms.size());

  for (__tgt_offload_entry *e = image->EntriesBegin; e != image->EntriesEnd; ++e)
    sym_vec->push_back(syms[e->name]);

  table->EntriesBegin = &*sym_vec->begin();
  table->EntriesEnd = &*sym_vec->end();
  return table;
}

void *__tgt_rtl_data_alloc(int32_t device_id, int64_t size, void *hst_ptr,
                           int32_t kind) {
  if (kind != TARGET_ALLOC_DEFAULT) {
    REPORT("Invalid target data allocation kind or requested allocator not "
           "implemented yet\n");
    return NULL;
  }
  DP("__tgt_rtl_data_alloc(device_id=%d, size=%ld, hst_ptr=" DPxMOD ")\n",
     device_id, size, DPxPTR(hst_ptr));
  if (device_id == HERODEV_SVM)
    return hst_ptr;

  uintptr_t dev_addr = 0;
  char *host = (char *)hero_dev_l2_malloc(hd, size, &dev_addr);
  if (!host)
    return NULL;
  l2_allocs[dev_addr] = {host, (size_t)size};
  return (void *)dev_addr;
}

int32_t __tgt_rtl_data_submit(int32_t device_id, void *tgt_ptr, void *hst_ptr,
                              int64_t size) {
  if (device_id == HERODEV_SVM) {
    assert(hst_ptr == tgt_ptr);
    return OFFLOAD_SUCCESS;
  }
  char *dst = l2_host_ptr(tgt_ptr, size);
  if (!dst)
    return OFFLOAD_FAIL;
  // Byte copy: memcpy can issue unaligned accesses to the device memory
  const char *src = (const char *)hst_ptr;
  for (int64_t i = 0; i < size; i++)
    dst[i] = src[i];
  hero_flush_range((unsigned long)dst, size);
  return OFFLOAD_SUCCESS;
}

int32_t __tgt_rtl_data_retrieve(int32_t device_id, void *hst_ptr, void *tgt_ptr,
                                int64_t size) {
  if (device_id == HERODEV_SVM) {
    assert(hst_ptr == tgt_ptr);
    return OFFLOAD_SUCCESS;
  }
  const char *src = l2_host_ptr(tgt_ptr, size);
  if (!src)
    return OFFLOAD_FAIL;
  hero_inval_range((unsigned long)src, size);
  char *dst = (char *)hst_ptr;
  for (int64_t i = 0; i < size; i++)
    dst[i] = src[i];
  return OFFLOAD_SUCCESS;
}

int32_t __tgt_rtl_data_delete(int32_t device_id, void *tgt_ptr) {
  DP("__tgt_rtl_data_delete(device_id=%d, tgt_ptr=" DPxMOD ")\n", device_id,
     DPxPTR(tgt_ptr));
  if (device_id == HERODEV_SVM)
    return OFFLOAD_SUCCESS;

  auto it = l2_allocs.find((uintptr_t)tgt_ptr);
  if (it == l2_allocs.end())
    return OFFLOAD_FAIL;
  hero_dev_l2_free(hd, (uintptr_t)it->second.host, it->first);
  l2_allocs.erase(it);
  return OFFLOAD_SUCCESS;
}

int32_t __tgt_rtl_run_target_team_region(int32_t device_id, void *tgt_entry_ptr,
                                         void **tgt_args,
                                         ptrdiff_t *tgt_offsets,
                                         int32_t arg_num, int32_t team_num,
                                         int32_t thread_limit,
                                         uint64_t loop_tripcount) {
  // The first argument is the task nowait flag, not passed to the device
  const int32_t first_arg = 1;
  const int32_t n_args = arg_num > first_arg ? arg_num - first_arg : 0;

  if (n_args > HERO_CALL_MAX_ARGS) {
    REPORT("Target region with %d arguments, at most %d are supported\n", n_args,
           HERO_CALL_MAX_ARGS);
    return OFFLOAD_FAIL;
  }

  // The arguments travel in the call itself
  struct hero_offload_call_args call;
  call.job_id = hero_job_id++;
  call._padding = 0;
  call.function_address = (uint32_t)(uintptr_t)tgt_entry_ptr;
  call.size = n_args * sizeof(uint64_t);
  for (int32_t i = 0; i < n_args; i++) {
    if (tgt_offsets[first_arg + i] != 0) {
      REPORT("Unimplemented: non-zero offset\n");
      return OFFLOAD_FAIL;
    }
    uint64_t arg = (uint64_t)tgt_args[first_arg + i];
    memcpy(call.payload + i * sizeof(arg), &arg, sizeof(arg));
  }

  hero_add_timestamp("offload_wait", __func__, 0);

  // Full only if the device is still busy with earlier calls
  while (hero_start_call(hd, &call))
    ;

  // Prints device output and traps while waiting
  struct hero_offload_result res;
  if (hero_wait_completion(hd, &res, 0)) {
    REPORT("Target region " DPxMOD " timed out\n", DPxPTR(tgt_entry_ptr));
    return OFFLOAD_FAIL;
  }
  if (res.message_tag == HERO_OFFLOAD_TRAP) {
    REPORT("Target region " DPxMOD " aborted by a trap on device core %u\n",
           DPxPTR(tgt_entry_ptr), res.trap.hart);
    hero_add_timestamp("offload_trap", __func__, 0);
    return OFFLOAD_FAIL;
  }
  if (res.message_tag != HERO_OFFLOAD_DONE || res.job_id != call.job_id) {
    REPORT("Unexpected result %u for job %u (expected done for job %u)\n",
           res.message_tag, res.job_id, call.job_id);
    return OFFLOAD_FAIL;
  }

  DP("Done offloading, cycles to execute kernel: %u, DMA wait: %u\n",
     res.done.cycles, res.done.dma_wait_cycles);
  hero_device_cycles[hero_num_device_cycles++] = res.done.cycles;
  hero_dma_cycles[hero_num_dma_cycles++] = res.done.dma_wait_cycles;
  hero_perf_cycles_dev[hero_num_perf_cycles_dev].tot = res.done.perf_tot;
  hero_perf_cycles_dev[hero_num_perf_cycles_dev].dma = res.done.perf_dma;
  hero_perf_cycles_dev[hero_num_perf_cycles_dev].issue = res.done.perf_issue;
  hero_perf_cycles_dev[hero_num_perf_cycles_dev].compute =
      res.done.perf_compute;
  hero_num_perf_cycles_dev++;
  hero_add_timestamp("offload_return", __func__, 0);

  return OFFLOAD_SUCCESS;
}

int32_t __tgt_rtl_run_target_region(int32_t device_id, void *tgt_entry_ptr,
                                    void **tgt_args, ptrdiff_t *tgt_offsets,
                                    int32_t arg_num) {
  // One team and the default number of threads
  return __tgt_rtl_run_target_team_region(device_id, tgt_entry_ptr, tgt_args,
                                          tgt_offsets, arg_num, 1, 0, 0);
}

#ifdef __cplusplus
}
#endif
