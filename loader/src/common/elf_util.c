#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>

#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <unistd.h>

#define LOG_TAG "zygisk-elfutil" LP_SELECT("32", "64")

#include "logging.h"

#include "elf_util.h"

#define SHT_GNU_HASH 0x6ffffff6

uint32_t ElfHash(const char *name) {
  uint32_t h = 0, g = 0;

  while (*name) {
    h = (h << 4) + (unsigned char)*name++;
    g = h & 0xf0000000;

    if (g) {
      h ^= g >> 24;
    }

    h &= ~g;
  }

  return h;
}

uint32_t GnuHash(const char *name) {
  uint32_t h = 5381;

  while (*name) {
    h = (h << 5) + h + (unsigned char)(*name++);
  }

  return h;
}

ElfW(Shdr) *offsetOf_Shdr(ElfW(Ehdr) *head, ElfW(Off) off) {
  return (ElfW(Shdr) *)(((uintptr_t)head) + off);
}

char *offsetOf_char(ElfW(Ehdr) *head, ElfW(Off) off) {
  return (char *)(((uintptr_t)head) + off);
}

ElfW(Sym) *offsetOf_Sym(ElfW(Ehdr) *head, ElfW(Off) off) {
  return (ElfW(Sym) *)(((uintptr_t)head) + off);
}

ElfW(Word) *offsetOf_Word(ElfW(Ehdr) *head, ElfW(Off) off) {
  return (ElfW(Word) *)(((uintptr_t)head) + off);
}

int dl_cb(struct dl_phdr_info *info, size_t size, void *data) {
  (void) size;

  if (info->dlpi_name == NULL)
    return 0;

  ElfImg *img = (ElfImg *)data;

  if (strstr(info->dlpi_name, img->elf)) {
    uintptr_t base = (uintptr_t)info->dlpi_addr;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
      const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
      if (phdr->p_type == PT_LOAD && phdr->p_offset == 0) {
        base = (uintptr_t)info->dlpi_addr + phdr->p_vaddr;
        break;
      }
    }
    img->base = (void *)base;

    return 1;
  }

  return 0;
}

bool _find_module_base(ElfImg *img) {
  dl_iterate_phdr(dl_cb, img);

  return img->base != NULL;
}

size_t calculate_valid_symtabs_amount(ElfImg *img) {
  size_t count = 0;

  if (img->symtab_start == NULL || img->symstr_offset_for_symtab == 0) {
    LOGE("Invalid symtab_start or symstr_offset_for_symtab, cannot count valid symbols");

    return 0;
  }

  ElfW(Shdr) *symtab_str_shdr = NULL;
  if (img->symtab && img->section_header && img->symtab->sh_link < img->header->e_shnum)
    symtab_str_shdr = (ElfW(Shdr) *)((uintptr_t)img->section_header + (size_t)img->symtab->sh_link * img->header->e_shentsize);

  for (ElfW(Off) i = 0; i < img->symtab_count; i++) {
    if (symtab_str_shdr && img->symtab_start[i].st_name >= symtab_str_shdr->sh_size) {
      LOGW("Symbol %zu has invalid name offset %u (>= %zu), skipping", (size_t)i, img->symtab_start[i].st_name, (size_t)symtab_str_shdr->sh_size);

      continue;
    }

    unsigned int st_type = ELF_ST_TYPE(img->symtab_start[i].st_info);
    if ((st_type == STT_FUNC || st_type == STT_OBJECT || st_type == STT_GNU_IFUNC) && img->symtab_start[i].st_size > 0 && img->symtab_start[i].st_name != 0)
      count++;
  }

  return count;
}

void ElfImg_destroy(ElfImg *img) {
  if (!img) return;

  if (img->symtabs_) {
    free(img->symtabs_);
    img->symtabs_ = NULL;
  }

  if (img->elf) {
    free(img->elf);
    img->elf = NULL;
  }

  if (img->header) {
    munmap(img->header, img->size);
    img->header = NULL;
  }

  free(img);
}

ElfImg *ElfImg_create(const char *elf, void *base) {
  ElfImg *img = (ElfImg *)calloc(1, sizeof(ElfImg));
  if (!img) {
    LOGE("Failed to allocate memory for ElfImg");

    return NULL;
  }

  img->elf = strdup(elf);
  if (!img->elf) {
    LOGE("Failed to duplicate elf path string");

    free(img);

    return NULL;
  }

  if (base) {
    /* INFO: Due to the use in zygisk-ptracer, we need to allow pre-
              fetched bases to be passed, as the linker (Android 7.1
              and below) is not loaded from dlopen, which makes it not
              be visible with dl_iterate_phdr.
    */
    img->base = base;

    LOGD("Using provided base address 0x%p for %s", base, elf);
  } else {
    if (!_find_module_base(img)) {
      LOGE("Failed to find module base for %s using dl_iterate_phdr", elf);

      ElfImg_destroy(img);

      return NULL;
    }
  }

  int fd = open(elf, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    LOGE("failed to open %s", elf);

    ElfImg_destroy(img);

    return NULL;
  }

  struct stat st;
  if (fstat(fd, &st) != 0) {
    LOGE("fstat() failed for %s", elf);

    close(fd);
    ElfImg_destroy(img);

    return NULL;
  }

  img->size = st.st_size;

  if (img->size <= sizeof(ElfW(Ehdr))) {
    LOGE("Invalid file size %zu for %s", img->size, elf);

    close(fd);
    ElfImg_destroy(img);

    return NULL;
  }

  img->header = (ElfW(Ehdr) *)mmap(NULL, img->size, PROT_READ, MAP_PRIVATE, fd, 0);

  close(fd);

  if (img->header == MAP_FAILED) {
    LOGE("mmap() failed for %s", elf);

    img->header = NULL;
    ElfImg_destroy(img);

    return NULL;
  }

  if (memcmp(img->header->e_ident, ELFMAG, SELFMAG) != 0 ||
      img->header->e_ident[EI_CLASS] != LP_SELECT(ELFCLASS32, ELFCLASS64)) {
    LOGE("Invalid ELF header for %s", elf);

    ElfImg_destroy(img);

    return NULL;
  }

  if (img->header->e_shoff == 0 || img->header->e_shentsize < sizeof(ElfW(Shdr)) || img->header->e_shnum == 0 ||
      img->header->e_shoff >= img->size ||
      (size_t)img->header->e_shnum > (img->size - (size_t)img->header->e_shoff) / img->header->e_shentsize) {
    LOGW("Section header table missing or invalid in %s", elf);
  } else {
    img->section_header = offsetOf_Shdr(img->header, img->header->e_shoff);
  }

  if (img->header->e_phoff == 0 || img->header->e_phentsize < sizeof(ElfW(Phdr)) || img->header->e_phnum == 0 ||
      img->header->e_phoff >= img->size ||
      (size_t)img->header->e_phnum > (img->size - (size_t)img->header->e_phoff) / img->header->e_phentsize) {
    LOGW("Program header table missing or invalid in %s", elf);
  }

  ElfW(Shdr) *dynsym_shdr = NULL;
  ElfW(Shdr) *symtab_shdr = NULL;

  char *section_str = NULL;
  size_t section_str_size = 0;
  if (img->section_header && img->header->e_shstrndx != SHN_UNDEF) {
    if (img->header->e_shstrndx < img->header->e_shnum) {
      ElfW(Shdr) *shstrtab_hdr = (ElfW(Shdr) *)((uintptr_t)img->section_header + (size_t)img->header->e_shstrndx * img->header->e_shentsize);
      if (shstrtab_hdr->sh_offset <= img->size && shstrtab_hdr->sh_size > 0 &&
          shstrtab_hdr->sh_size <= img->size - shstrtab_hdr->sh_offset) {
        char *candidate = offsetOf_char(img->header, shstrtab_hdr->sh_offset);
        if (candidate[shstrtab_hdr->sh_size - 1] == '\0') {
          section_str = candidate;
          section_str_size = shstrtab_hdr->sh_size;
        }
      }
    } else {
      LOGW("Section header string table index (%u) out of bounds (%u)", img->header->e_shstrndx, img->header->e_shnum);
    }
  } else {
    LOGW("Section header string table index not set or no section headers");
  }

  if (img->section_header) {
    uintptr_t shoff = (uintptr_t)img->section_header;
    for (int i = 0; i < img->header->e_shnum; i++, shoff += img->header->e_shentsize) {
      ElfW(Shdr) *section_h = (ElfW(Shdr) *)shoff;
      if (section_h->sh_type != SHT_NOBITS &&
          (section_h->sh_offset > img->size || section_h->sh_size > img->size - section_h->sh_offset)) {
        continue;
      }

      const char *sname = (section_str && section_h->sh_name < section_str_size) ? (section_h->sh_name + section_str) : "<?>";
      size_t entsize = section_h->sh_entsize;

      switch (section_h->sh_type) {
        case SHT_DYNSYM: {
          dynsym_shdr = section_h;
          img->dynsym_offset = section_h->sh_offset;
          img->dynsym_start = offsetOf_Sym(img->header, img->dynsym_offset);

          break;
        }
        case SHT_SYMTAB: {
          if (strcmp(sname, ".symtab") == 0) {
            symtab_shdr = section_h;
            img->symtab_offset = section_h->sh_offset;
            img->symtab_size = section_h->sh_size;

            if (entsize >= sizeof(ElfW(Sym))) img->symtab_count = img->symtab_size / entsize;
            else {
              LOGW("Section %s has invalid sh_entsize %zu", sname, entsize);
              img->symtab_count = 0;
            }

            img->symtab_start = offsetOf_Sym(img->header, img->symtab_offset);
          }

          break;
        }
        case SHT_STRTAB: break;
        case SHT_PROGBITS: break;
        case SHT_HASH: {
          ElfW(Word) *d_un = offsetOf_Word(img->header, section_h->sh_offset);

          if (section_h->sh_size >= 2 * sizeof(ElfW(Word))) {
            uint32_t nb = d_un[0];
            uint32_t nc = d_un[1];
            size_t avail_words = section_h->sh_size / sizeof(ElfW(Word)) - 2;

            if (nb > 0 && nc > 0 && nb <= avail_words && nc <= avail_words - nb) {
              img->nbucket_ = nb;
              img->nchain_ = nc;
              img->bucket_ = d_un + 2;
              img->chain_ = img->bucket_ + img->nbucket_;
            } else {
              LOGW("Invalid SHT_HASH size or nbucket count in section %s", sname);
              img->nbucket_ = 0;
              img->nchain_ = 0;
            }
          } else {
            LOGW("SHT_HASH section %s too small", sname);
          }

          break;
        }
        case SHT_GNU_HASH: {
          ElfW(Word) *d_buf = offsetOf_Word(img->header, section_h->sh_offset);

          if (section_h->sh_size >= 4 * sizeof(ElfW(Word))) {
            uint32_t nbuckets = d_buf[0];
            uint32_t symndx = d_buf[1];
            uint32_t bloom_size = d_buf[2];
            uint32_t shift2 = d_buf[3];

            size_t rem = section_h->sh_size - 4 * sizeof(ElfW(Word));
            bool ok = nbuckets > 0 && bloom_size > 0 && shift2 < 32 &&
                      (size_t)bloom_size <= rem / sizeof(uintptr_t);
            if (ok) {
              rem -= (size_t)bloom_size * sizeof(uintptr_t);
              ok = (size_t)nbuckets <= rem / sizeof(uint32_t);
            }

            if (ok) {
              rem -= (size_t)nbuckets * sizeof(uint32_t);
              size_t chain_count = rem / sizeof(uint32_t);
              ok = chain_count > 0;
              if (ok) {
                img->gnu_nbucket_ = nbuckets;
                img->gnu_symndx_ = symndx;
                img->gnu_bloom_size_ = bloom_size;
                img->gnu_shift2_ = shift2;
                img->gnu_bloom_filter_ = (uintptr_t *)(d_buf + 4);
                img->gnu_bucket_ = (uint32_t *)(img->gnu_bloom_filter_ + img->gnu_bloom_size_);
                img->gnu_chain_ = img->gnu_bucket_ + img->gnu_nbucket_;
                img->gnu_chain_count_ = chain_count;

                uintptr_t chain_start_offset = (uintptr_t)img->gnu_chain_ - (uintptr_t)img->header;
                if (chain_start_offset < section_h->sh_offset || chain_start_offset >= section_h->sh_offset + section_h->sh_size) {
                  LOGW("Calculated GNU hash chain seems out of bounds for section %s", sname);

                  img->gnu_nbucket_ = 0;
                  img->gnu_chain_count_ = 0;
                }
              }
            }
            if (!ok) {
              LOGW("Invalid SHT_GNU_HASH size or parameters in section %s", sname);

              img->gnu_nbucket_ = 0;
              img->gnu_chain_count_ = 0;
            }
          } else {
            LOGW("SHT_GNU_HASH section %s too small", sname);
          }

          break;
        }
      }
    }
  }

  ElfW(Shdr) *shdr_base = img->section_header;

  if (dynsym_shdr && shdr_base) {
    img->dynsym = dynsym_shdr;

    if (dynsym_shdr->sh_link < img->header->e_shnum) {
      ElfW(Shdr) *linked_strtab = (ElfW(Shdr) *)((uintptr_t)shdr_base + (size_t)dynsym_shdr->sh_link * img->header->e_shentsize);

      if (linked_strtab->sh_type == SHT_STRTAB &&
          linked_strtab->sh_offset <= img->size &&
          linked_strtab->sh_size > 0 &&
          linked_strtab->sh_size <= img->size - linked_strtab->sh_offset &&
          offsetOf_char(img->header, linked_strtab->sh_offset)[linked_strtab->sh_size - 1] == '\0') {
        img->strtab = linked_strtab;
        img->symstr_offset = linked_strtab->sh_offset;
        img->strtab_start = (void *)offsetOf_char(img->header, img->symstr_offset);
      } else {
        LOGW("Section %u linked by .dynsym is invalid SHT_STRTAB (type %u)", dynsym_shdr->sh_link, linked_strtab->sh_type);
      }
    } else {
      LOGE(".dynsym sh_link (%u) is out of bounds (%u)", dynsym_shdr->sh_link, img->header->e_shnum);
    }
  }

  if (symtab_shdr && shdr_base) {
    img->symtab = symtab_shdr;

    if (symtab_shdr->sh_link < img->header->e_shnum) {
      ElfW(Shdr) *linked_strtab = (ElfW(Shdr) *)((uintptr_t)shdr_base + (size_t)symtab_shdr->sh_link * img->header->e_shentsize);

      if (linked_strtab->sh_type == SHT_STRTAB &&
          linked_strtab->sh_offset <= img->size &&
          linked_strtab->sh_size > 0 &&
          linked_strtab->sh_size <= img->size - linked_strtab->sh_offset &&
          offsetOf_char(img->header, linked_strtab->sh_offset)[linked_strtab->sh_size - 1] == '\0') {
        /* INFO: For linear lookup */
        img->symstr_offset_for_symtab = linked_strtab->sh_offset;
      } else {
        LOGW("Section %u linked by .symtab is invalid SHT_STRTAB (type %u)", symtab_shdr->sh_link, linked_strtab->sh_type);

        img->symstr_offset_for_symtab = 0;
      }
    } else {
      LOGE(".symtab sh_link (%u) is out of bounds (%u)", symtab_shdr->sh_link, img->header->e_shnum);

      img->symstr_offset_for_symtab = 0;
    }
  } else {
    img->symtab_start = NULL;
    img->symtab_count = 0;
    img->symstr_offset_for_symtab = 0;
  }

  bool bias_calculated = false;
  if (img->header->e_phoff > 0 && img->header->e_phnum > 0 &&
      img->header->e_phentsize >= sizeof(ElfW(Phdr)) &&
      img->header->e_phoff < img->size &&
      (size_t)img->header->e_phnum <= (img->size - (size_t)img->header->e_phoff) / img->header->e_phentsize) {
    uintptr_t phdr_base = (uintptr_t)img->header + img->header->e_phoff;

    for (int i = 0; i < img->header->e_phnum; ++i) {
      ElfW(Phdr) *p = (ElfW(Phdr) *)(phdr_base + (size_t)i * img->header->e_phentsize);
      if (p->p_type == PT_LOAD && p->p_offset == 0) {
        img->bias = p->p_vaddr - p->p_offset;
        bias_calculated = true;

        LOGD("Calculated bias %ld from PT_LOAD segment %d (vaddr %lx)", (long)img->bias, i, (unsigned long)p->p_vaddr);

        break;
      }
    }

    if (!bias_calculated) for (int i = 0; i < img->header->e_phnum; ++i) {
      ElfW(Phdr) *p = (ElfW(Phdr) *)(phdr_base + (size_t)i * img->header->e_phentsize);
      if (p->p_type != PT_LOAD) continue;

      img->bias = p->p_vaddr - p->p_offset;
      bias_calculated = true;

      LOGD("Calculated bias %ld from first PT_LOAD segment %d (vaddr %lx, offset %lx)",
          (long)img->bias, i, (unsigned long)p->p_vaddr, (unsigned long)p->p_offset);

      break;
    }
  }

  if (!bias_calculated)
    LOGE("Failed to calculate bias for %s. Assuming bias is 0.", elf);

  if (!img->dynsym_start || !img->strtab_start) {
    if (img->header->e_type == ET_DYN) LOGE("Failed to find .dynsym or its string table (.dynstr) in %s", elf);
    else LOGW("No .dynsym or .dynstr found in %s (might be expected for ET_EXEC)", elf);
  }

  if (!img->gnu_bucket_ && !img->bucket_)
    LOGW("No hash table (.gnu.hash or .hash) found in %s. Dynamic symbol lookup might be slow or fail.", elf);

  return img;
}

bool _load_symtabs(ElfImg *img) {
  if (img->symtabs_) return true;

  if (!img->symtab_start || img->symstr_offset_for_symtab == 0 || img->symtab_count == 0) return false;

  img->symtabs_count_ = calculate_valid_symtabs_amount(img);
  if (img->symtabs_count_ == 0) {
    LOGW("No valid symbols (FUNC/OBJECT with size > 0) found in .symtab for %s", img->elf);

    return false;
  }

  img->symtabs_ = calloc(img->symtabs_count_, sizeof(ElfW(Sym) *));
  if (!img->symtabs_) {
    LOGE("Failed to allocate memory for symtabs array");

    return false;
  }

  char *symtab_strings = offsetOf_char(img->header, img->symstr_offset_for_symtab);
  size_t current_valid_index = 0;

  for (ElfW(Off) pos = 0; pos < img->symtab_count; pos++) {
    ElfW(Sym) *current_sym = &img->symtab_start[pos];
    unsigned int st_type = ELF_ST_TYPE(current_sym->st_info);

    if ((st_type == STT_FUNC || st_type == STT_OBJECT || st_type == STT_GNU_IFUNC) && current_sym->st_size > 0 && current_sym->st_name != 0) {
      const char *st_name = symtab_strings + current_sym->st_name;
      if (!st_name)
        continue;

      ElfW(Shdr) *symtab_str_shdr = (ElfW(Shdr) *)((uintptr_t)img->section_header + (size_t)img->symtab->sh_link * img->header->e_shentsize);
      if (current_sym->st_name >= symtab_str_shdr->sh_size) {
        LOGE("Symbol name offset out of bounds");

        continue;
      }

      img->symtabs_[current_valid_index] = current_sym;

      current_valid_index++;
      if (current_valid_index == img->symtabs_count_) break;
    }
  }

  return true;
}

ElfW(Addr) GnuLookup(ElfImg *restrict img, const char *name, uint32_t hash, unsigned char *sym_type) {
  if (img->gnu_nbucket_ == 0 || img->gnu_bloom_size_ == 0 || !img->gnu_bloom_filter_ || !img->gnu_bucket_ || !img->gnu_chain_ || !img->dynsym_start || !img->strtab_start)
    return 0;

  static const size_t bloom_mask_bits = sizeof(uintptr_t) * 8;

  size_t bloom_idx = (hash / bloom_mask_bits) % img->gnu_bloom_size_;
  uintptr_t bloom_word = img->gnu_bloom_filter_[bloom_idx];
  uintptr_t mask = ((uintptr_t)1 << (hash % bloom_mask_bits)) |
                   ((uintptr_t)1 << ((hash >> img->gnu_shift2_) % bloom_mask_bits));

  if ((mask & bloom_word) != mask) {
    /* INFO: Very loggy -- generates too much noise. GNU is rarely used for Zygisk context. */
    /* LOGW("Symbol '%s' (hash %u) filtered out by GNU Bloom Filter (idx %zu, mask 0x%lx, word 0x%lx)",
           name, hash, bloom_idx, (unsigned long)mask, (unsigned long)bloom_word);
    */

    return 0;
  }

  uint32_t sym_index = img->gnu_bucket_[hash % img->gnu_nbucket_];
  if (sym_index < img->gnu_symndx_) {
    LOGW("Symbol %s hash %u maps to bucket %u index %u (below gnu_symndx %u), not exported?", name, hash, hash % img->gnu_nbucket_, sym_index, img->gnu_symndx_);

    return 0;
  }

  char *strings = (char *)img->strtab_start;
  if (!img->dynsym || img->dynsym->sh_entsize < sizeof(ElfW(Sym)) || !img->strtab) {
    return 0;
  }

  ElfW(Word) dynsym_count = img->dynsym->sh_size / img->dynsym->sh_entsize;
  uint32_t chain_idx = sym_index - img->gnu_symndx_;
  if (sym_index >= dynsym_count || chain_idx >= img->gnu_chain_count_) {
    LOGE("Symbol index %u out of bounds", sym_index);

    return 0;
  }

  uint32_t chain_val = img->gnu_chain_[chain_idx];

  ElfW(Sym) *sym = img->dynsym_start + sym_index;

  if (sym->st_name >= img->strtab->sh_size) {
    LOGE("Symbol name offset %u out of bounds", sym->st_name);

    return 0;
  }

  if ((((chain_val ^ hash) >> 1) == 0 && strcmp(name, strings + sym->st_name) == 0) && sym->st_shndx != SHN_UNDEF) {
    unsigned int type = ELF_ST_TYPE(sym->st_info);
    if (sym_type) *sym_type = type;

    return sym->st_value;
  }

  while ((chain_val & 1) == 0) {
    if (sym_index == UINT32_MAX) return 0;
    sym_index++;
    chain_idx = sym_index - img->gnu_symndx_;

    if (sym_index >= dynsym_count || chain_idx >= img->gnu_chain_count_) {
      LOGE("Symbol index %u out of bounds during chain walk", sym_index);

      return 0;
    }

    chain_val = img->gnu_chain_[chain_idx];
    sym = img->dynsym_start + sym_index;

    if (sym->st_name >= img->strtab->sh_size) {
      LOGE("Symbol name offset %u out of bounds", sym->st_name);

      break;
    }

    if ((((chain_val ^ hash) >> 1) == 0 && strcmp(name, strings + sym->st_name) == 0) && sym->st_shndx != SHN_UNDEF) {
      unsigned int type = ELF_ST_TYPE(sym->st_info);
      if (sym_type) *sym_type = type;

      return sym->st_value;
    }
  }

  return 0;
}

ElfW(Addr) ElfLookup(ElfImg *restrict img, const char *restrict name, uint32_t hash, unsigned char *sym_type) {
  if (img->nbucket_ == 0 || img->nchain_ == 0 || !img->bucket_ || !img->chain_ ||
      !img->dynsym || img->dynsym->sh_entsize < sizeof(ElfW(Sym)) ||
      !img->dynsym_start || !img->strtab || !img->strtab_start)
    return 0;

  char *strings = (char *)img->strtab_start;
  ElfW(Word) dynsym_count = img->dynsym->sh_size / img->dynsym->sh_entsize;
  size_t steps = 0;

  for (size_t n = img->bucket_[hash % img->nbucket_]; n != STN_UNDEF && steps < img->nchain_; n = img->chain_[n], steps++) {
    if (n >= img->nchain_ || n >= dynsym_count) break;

    ElfW(Sym) *sym = img->dynsym_start + n;
    if (sym->st_name >= img->strtab->sh_size) continue;

    if (strcmp(name, strings + sym->st_name) == 0 && sym->st_shndx != SHN_UNDEF) {
      unsigned int type = ELF_ST_TYPE(sym->st_info);
      if (sym_type) *sym_type = type;

      return sym->st_value;
    }
  }

  return 0;
}

ElfW(Addr) LinearLookup(ElfImg *img, const char *restrict name, unsigned char *sym_type) {
  if (!_load_symtabs(img)) return 0;

  if (img->symtabs_count_ == 0) {
    LOGW("No valid symbols (FUNC/OBJECT with size > 0) found in .symtab for %s", img->elf);

    return 0;
  }

  for (size_t i = 0; i < img->symtabs_count_; i++) {
    ElfW(Sym) *sym = img->symtabs_[i];

    const char *sym_name = offsetOf_char(img->header, img->symstr_offset_for_symtab) + sym->st_name;
    if (sym->st_shndx == SHN_UNDEF || strcmp(name, sym_name) != 0)
      continue;

    unsigned int type = ELF_ST_TYPE(sym->st_info);
    if (sym_type) *sym_type = type;

    return sym->st_value;
  }

  return 0;
}

ElfW(Addr) LinearLookupByPrefix(ElfImg *img, const char *prefix, unsigned char *sym_type) {
  if (!_load_symtabs(img)) return 0;

  if (img->symtabs_count_ == 0) {
    LOGW("No valid symbols (FUNC/OBJECT with size > 0) found in .symtab for %s", img->elf);

    return 0;
  }

  size_t prefix_len = strlen(prefix);
  if (prefix_len == 0) return 0;

  for (size_t i = 0; i < img->symtabs_count_; i++) {
    ElfW(Sym) *sym = img->symtabs_[i];

    const char *name = offsetOf_char(img->header, img->symstr_offset_for_symtab) + sym->st_name;
    if (sym->st_shndx == SHN_UNDEF || strncmp(name, prefix, prefix_len) != 0)
      continue;

    unsigned int type = ELF_ST_TYPE(sym->st_info);
    if (sym_type) *sym_type = type;

    return sym->st_value;
  }

  return 0;
}

ElfW(Addr) getSymbOffset(ElfImg *img, const char *name, unsigned char *sym_type) {
  ElfW(Addr) offset = 0;

  offset = GnuLookup(img, name, GnuHash(name), sym_type);
  if (offset != 0) return offset;

  offset = ElfLookup(img, name, ElfHash(name), sym_type);
  if (offset != 0) return offset;

  offset = LinearLookup(img, name, sym_type);
  if (offset != 0) return offset;

  return 0;
}

#ifdef __aarch64__
  /* INFO: Struct containing information about hardware capabilities used in resolver. This
             struct information is pulled directly from the AOSP code.

     SOURCES:
      - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/libc/include/sys/ifunc.h#53
  */
  struct __ifunc_arg_t {
    unsigned long _size;
    unsigned long _hwcap;
    unsigned long _hwcap2;
  };

  /* INFO: This is a constant used in the AOSP code to indicate that the struct __ifunc_arg_t
             contains hardware capabilities.

     SOURCES:
      - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/libc/include/sys/ifunc.h#74
  */
  #define _IFUNC_ARG_HWCAP (1ULL << 62)
#elif defined(__riscv)
  /* INFO: Struct used in Linux RISC-V architecture to probe hardware capabilities.

     SOURCES:
      - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/libc/kernel/uapi/asm-riscv/asm/hwprobe.h#10
  */
  struct riscv_hwprobe {
    int64_t key;
    uint64_t value;
  };

  /* INFO: This function is used in the AOSP code to probe hardware capabilities on RISC-V architecture
             by calling the syscall __NR_riscv_hwprobe and passing the parameters that will filled with
             the device hardware capabilities.

     SOURCES:
      - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/libc/bionic/vdso.cpp#86
  */
  int __riscv_hwprobe(struct riscv_hwprobe *pairs, size_t pair_count, size_t cpu_count, unsigned long *cpus, unsigned flags) {
    register long a0 __asm__("a0") = (long)pairs;
    register long a1 __asm__("a1") = pair_count;
    register long a2 __asm__("a2") = cpu_count;
    register long a3 __asm__("a3") = (long)cpus;
    register long a4 __asm__("a4") = flags;
    register long a7 __asm__("a7") = __NR_riscv_hwprobe;

    __asm__ volatile(
      "ecall"
      : "=r"(a0)
      : "r"(a0), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a7)
      : "memory"
    );

    return -a0;
  }

  /* INFO: This is a function pointer type that points how the signature of the __riscv_hwprobe
             function is.

     SOURCES:
      - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/libc/include/sys/hwprobe.h#62
  */
  typedef int (*__riscv_hwprobe_t)(struct riscv_hwprobe *__pairs, size_t __pair_count, size_t __cpu_count, unsigned long *__cpus, unsigned __flags);
#endif

/* INFO: GNU ifuncs (indirect functions) are functions that does not execute the code by itself,
           but instead lead to other functions that may very according to hardware capabilities,
           or other reasons, depending of the architecture.

         This function is based on AOSP's (Android Open Source Project) code, and resolves the
           indirect symbol, leading to the correct, most appropriate for the hardware, symbol.

    SOURCES:
     - https://android.googlesource.com/platform/bionic/+/refs/tags/android-16.0.0_r1/linker/linker.cpp#2594
     - https://android.googlesource.com/platform/bionic/+/tags/android-16.0.0_r1/libc/bionic/bionic_call_ifunc_resolver.cpp#41
*/
static ElfW(Addr) handle_indirect_symbol(ElfImg *img, ElfW(Off) offset) {
  ElfW(Addr) resolver_addr = (ElfW(Addr))((uintptr_t)img->base + offset - img->bias);

  #ifdef __aarch64__
    typedef ElfW(Addr) (*ifunc_resolver_t)(uint64_t, struct __ifunc_arg_t *);

    struct __ifunc_arg_t args = {
      ._size = sizeof(struct __ifunc_arg_t),
      ._hwcap = getauxval(AT_HWCAP),
      ._hwcap2 = getauxval(AT_HWCAP2)
    };

    return ((ifunc_resolver_t)resolver_addr)(args._hwcap | _IFUNC_ARG_HWCAP, &args);
  #elif defined(__arm__)
      typedef ElfW(Addr) (*ifunc_resolver_t)(unsigned long);

      return ((ifunc_resolver_t)resolver_addr)(getauxval(AT_HWCAP));
  #elif defined(__riscv)
    typedef ElfW(Addr) (*ifunc_resolver_t)(uint64_t, __riscv_hwprobe_t, void *);

    return ((ifunc_resolver_t)resolver_addr)(getauxval(AT_HWCAP), __riscv_hwprobe, NULL);
  #else
    typedef ElfW(Addr) (*ifunc_resolver_t)(void);

    return ((ifunc_resolver_t)resolver_addr)();
  #endif
}

ElfW(Addr) getSymbAddress(ElfImg *img, const char *name) {
  unsigned char sym_type = 0;
  ElfW(Addr) offset = getSymbOffset(img, name, &sym_type);

  if (offset == 0 || !img->base) return 0;

  if (sym_type == STT_GNU_IFUNC) {
    LOGD("Resolving STT_GNU_IFUNC symbol %s", name);

    return handle_indirect_symbol(img, offset);
  }

  return (ElfW(Addr))((uintptr_t)img->base + offset - img->bias);
}

ElfW(Addr) getSymbAddressByPrefix(ElfImg *img, const char *prefix) {
  unsigned char sym_type = 0;
  ElfW(Addr) offset = LinearLookupByPrefix(img, prefix, &sym_type);

  if (offset == 0 || !img->base) return 0;

  if (sym_type == STT_GNU_IFUNC) {
    LOGD("Resolving STT_GNU_IFUNC symbol by prefix %s", prefix);

    return handle_indirect_symbol(img, offset);
  }

  return (ElfW(Addr))((uintptr_t)img->base + offset - img->bias);
}

void *getSymbValueByPrefix(ElfImg *img, const char *prefix) {
  ElfW(Addr) address = getSymbAddressByPrefix(img, prefix);

  return address == 0 ? NULL : *((void **)address);
}
