// The little of <elf.h> that is needed to read Quin's kernel.
#pragma once
#include <cstdint>
constexpr char ELFMAG[] = "\177ELF";
enum { EI_CLASS = 4, ELFCLASS64 = 2, EM_X86_64 = 62, ET_DYN = 3, PT_LOAD = 1, PF_X = 1, SHT_SYMTAB = 2, SHT_NOBITS = 8, SHN_UNDEF = 0, STT_NOTYPE = 0, STT_FUNC = 2 };
struct Elf64_Ehdr {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};
struct Elf64_Phdr { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; };
struct Elf64_Shdr { uint32_t sh_name, sh_type; uint64_t sh_flags, sh_addr, sh_offset, sh_size; uint32_t sh_link, sh_info; uint64_t sh_addralign, sh_entsize; };
struct Elf64_Sym { uint32_t st_name; unsigned char st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; };
#define ELF64_ST_TYPE(i) ((i) & 15)
