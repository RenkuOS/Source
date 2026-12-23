/* SPDX-License-Identifier: MIT */
/*
 * Checks symbol lookup through DT_GNU_HASH and DT_HASH in runtime_loader.
 *
 * gnu_hash_lookup_test <gnu-only lib> <sysv-only lib>
 *	The executable is linked against the GNU-hash-only copy of
 *	gnu_hash_lookup_module.c, so its versioned, weak and data references are
 *	resolved through the GNU hash table at load time. Then both copies are
 *	dlopen()ed and the same hits, misses, versions and types are checked.
 *
 * gnu_hash_lookup_test sweep [<library> ...]
 *	Loads the libraries and, for every image of the team, looks up every
 *	exported symbol with get_image_symbol() and compares the result with the
 *	address in the file's .dynsym. Also checks that names that are not in an
 *	image are not found there.
 *
 * test_gnu_hash_lookup.sh builds and runs both.
 */
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>


static int sFailures = 0;

#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__); \
			fputc('\n', stderr); \
			sFailures++; \
		} \
	} while (0)


/* references resolved at load time through the GNU hash table */
extern int gh_fn_000(void);
extern int gh_fn_517(void);
extern int gh_fn_999(void);
extern int gh_ver(void);
extern int gh_ver_old(void);
__asm__(".symver gh_ver_old, gh_ver@GH_1");
extern int gh_only_v1(void);
extern int gh_weak(void);
extern int gh_data;


typedef int (*int_function)(void);


static image_id
find_image(const char* path)
{
	const char* name = strrchr(path, '/') != NULL ? strrchr(path, '/') + 1 : path;
	int32 cookie = 0;
	image_info info;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		const char* infoName = strrchr(info.name, '/');
		infoName = infoName != NULL ? infoName + 1 : info.name;
		if (strcmp(infoName, name) == 0)
			return info.id;
	}
	return -1;
}


static void
check_load_time_references(void)
{
	CHECK(gh_fn_000() == 0, "gh_fn_000");
	CHECK(gh_fn_517() == 517, "gh_fn_517");
	CHECK(gh_fn_999() == 999, "gh_fn_999");
	CHECK(gh_ver() == 2, "gh_ver@@GH_2 returned %d", gh_ver());
	CHECK(gh_ver_old() == 1, "gh_ver@GH_1 returned %d", gh_ver_old());
	CHECK(gh_only_v1() == 11, "gh_only_v1");
	CHECK(gh_weak() == 1, "gh_weak");
	CHECK(gh_data == 42, "gh_data");
}


static void
check_library(const char* path)
{
	void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	CHECK(handle != NULL, "dlopen(%s): %s", path, dlerror());
	if (handle == NULL)
		return;

	char name[64];
	for (int i = 0; i < 1000; i++) {
		snprintf(name, sizeof(name), "gh_fn_%03d", i);
		int_function function = (int_function)dlsym(handle, name);
		CHECK(function != NULL && function() == i, "%s: %s", path, name);
	}

	/* misses: mostly rejected by the Bloom filter, some reach a chain */
	for (int i = 0; i < 20000; i++) {
		snprintf(name, sizeof(name), i % 2 == 0 ? "gh_fn_%04d" : "gh_miss_%d",
			i + 1000);
		CHECK(dlsym(handle, name) == NULL, "%s: found %s", path, name);
	}
	CHECK(dlsym(handle, "gh_ver_1") == NULL, "%s: local gh_ver_1", path);
	CHECK(dlsym(handle, "gh_fn_") == NULL, "%s: gh_fn_", path);
	CHECK(dlsym(handle, "") == NULL, "%s: empty name", path);

	int_function function = (int_function)dlsym(handle, "gh_ver");
	CHECK(function != NULL && function() == 2, "%s: default gh_ver", path);
	function = (int_function)dlsym(handle, "gh_only_v1");
	CHECK(function != NULL && function() == 11, "%s: gh_only_v1", path);
	function = (int_function)dlsym(handle, "gh_weak");
	CHECK(function != NULL && function() == 1, "%s: gh_weak", path);
	int* data = (int*)dlsym(handle, "gh_data");
	CHECK(data != NULL && *data == 42, "%s: gh_data", path);

	image_id image = find_image(path);
	CHECK(image >= 0, "%s: no image", path);
	void* address;
	CHECK(get_image_symbol(image, "gh_data", B_SYMBOL_TYPE_TEXT, &address)
		!= B_OK, "%s: gh_data found as text", path);
	CHECK(get_image_symbol(image, "gh_data", B_SYMBOL_TYPE_DATA, &address)
		== B_OK && address == data, "%s: gh_data as data", path);
	CHECK(get_image_symbol(image, "gh_fn_123", B_SYMBOL_TYPE_TEXT, &address)
		== B_OK && ((int_function)address)() == 123, "%s: gh_fn_123", path);

	dlclose(handle);
}


#if B_HAIKU_64_BIT
typedef Elf64_Ehdr elf_ehdr;
typedef Elf64_Phdr elf_phdr;
typedef Elf64_Shdr elf_shdr;
typedef Elf64_Sym elf_sym;
typedef Elf64_Dyn elf_dyn;
#define SYM_BIND ELF64_ST_BIND
#define SYM_TYPE ELF64_ST_TYPE
#else
typedef Elf32_Ehdr elf_ehdr;
typedef Elf32_Phdr elf_phdr;
typedef Elf32_Shdr elf_shdr;
typedef Elf32_Sym elf_sym;
typedef Elf32_Dyn elf_dyn;
#define SYM_BIND ELF32_ST_BIND
#define SYM_TYPE ELF32_ST_TYPE
#endif


static int
compare_names(const void* a, const void* b)
{
	return strcmp(*(const char* const*)a, *(const char* const*)b);
}


static void
sweep_image(const image_info* info)
{
	int fd = open(info->name, O_RDONLY);
	if (fd < 0)
		return;
	struct stat st;
	fstat(fd, &st);
	const uint8* file = (const uint8*)mmap(NULL, st.st_size, PROT_READ,
		MAP_PRIVATE, fd, 0);
	close(fd);
	if (file == MAP_FAILED)
		return;

	const elf_ehdr* header = (const elf_ehdr*)file;
	const elf_phdr* programHeaders = (const elf_phdr*)(file + header->e_phoff);
	const elf_shdr* sections = (const elf_shdr*)(file + header->e_shoff);

	/* info->text is the start of the lowest non-writable segment's pages */
	addr_t textVaddr = ~(addr_t)0;
	bool hasHash = false, hasGnuHash = false;
	for (int i = 0; i < header->e_phnum; i++) {
		const elf_phdr* ph = &programHeaders[i];
		if (ph->p_type == PT_LOAD && (ph->p_flags & PF_WRITE) == 0
			&& ph->p_vaddr < textVaddr) {
			textVaddr = ph->p_vaddr;
		}
		if (ph->p_type == PT_DYNAMIC) {
			const elf_dyn* d = (const elf_dyn*)(file + ph->p_offset);
			for (; d->d_tag != DT_NULL; d++) {
				hasHash |= d->d_tag == DT_HASH;
				hasGnuHash |= d->d_tag == DT_GNU_HASH;
			}
		}
	}
	addr_t delta = (addr_t)info->text - (textVaddr & ~(addr_t)(B_PAGE_SIZE - 1));

	const elf_sym* symbols = NULL;
	const uint16* versions = NULL;
	const char* strings = NULL;
	size_t count = 0;
	for (int i = 0; i < header->e_shnum; i++) {
		if (sections[i].sh_type == SHT_DYNSYM) {
			symbols = (const elf_sym*)(file + sections[i].sh_offset);
			count = sections[i].sh_size / sizeof(elf_sym);
			strings = (const char*)(file + sections[sections[i].sh_link].sh_offset);
		} else if (sections[i].sh_type == SHT_GNU_versym)
			versions = (const uint16*)(file + sections[i].sh_offset);
	}
	if (symbols == NULL) {
		munmap((void*)file, st.st_size);
		return;
	}

	/* Names defined more than once (several versions) are skipped. */
	const char** names = (const char**)malloc(count * sizeof(char*));
	size_t nameCount = 0;
	for (size_t i = 1; i < count; i++) {
		if (symbols[i].st_shndx != SHN_UNDEF)
			names[nameCount++] = strings + symbols[i].st_name;
	}
	qsort(names, nameCount, sizeof(char*), compare_names);

	int checked = 0, failures = sFailures;
	for (size_t i = 1; i < count; i++) {
		const elf_sym* symbol = &symbols[i];
		int bind = SYM_BIND(symbol->st_info);
		int type = SYM_TYPE(symbol->st_info);
		const char* name = strings + symbol->st_name;
		if (symbol->st_shndx == SHN_UNDEF || symbol->st_shndx == SHN_ABS
			|| (bind != STB_GLOBAL && bind != STB_WEAK)
			|| (type != STT_FUNC && type != STT_OBJECT))
			continue;
		if (versions != NULL && ((versions[i] & 0x8000) != 0 || versions[i] == 0))
			continue;
		/* get_image_symbol() refuses these on purpose */
		if (strcmp(name, B_INIT_BEFORE_FUNCTION_NAME) == 0
			|| strcmp(name, B_INIT_AFTER_FUNCTION_NAME) == 0
			|| strcmp(name, B_TERM_BEFORE_FUNCTION_NAME) == 0
			|| strcmp(name, B_TERM_AFTER_FUNCTION_NAME) == 0)
			continue;
		const char** found = (const char**)bsearch(&name, names, nameCount,
			sizeof(char*), compare_names);
		if ((found > names && strcmp(found[-1], name) == 0)
			|| (found + 1 < names + nameCount && strcmp(found[1], name) == 0))
			continue;

		void* address = NULL;
		status_t status = get_image_symbol(info->id, name, B_SYMBOL_TYPE_ANY,
			&address);
		CHECK(status == B_OK && (addr_t)address == symbol->st_value + delta,
			"%s: %s: %s, %p, expected %p", info->name, name, strerror(status),
			address, (void*)(symbol->st_value + delta));

		char missing[512];
		snprintf(missing, sizeof(missing), "%s_gh_missing", name);
		CHECK(get_image_symbol(info->id, missing, B_SYMBOL_TYPE_ANY, &address)
			!= B_OK, "%s: found %s", info->name, missing);
		checked++;
	}
	printf("%-48s %s%s %6d symbols, %d failures\n", info->name,
		hasHash ? "HASH " : "", hasGnuHash ? "GNU_HASH" : "", checked,
		sFailures - failures);

	free(names);
	munmap((void*)file, st.st_size);
}


int
main(int argc, char** argv)
{
	if (argc >= 2 && strcmp(argv[1], "sweep") == 0) {
		for (int i = 2; i < argc; i++) {
			CHECK(dlopen(argv[i], RTLD_NOW | RTLD_LOCAL) != NULL, "dlopen(%s): %s",
				argv[i], dlerror());
		}
		int32 cookie = 0;
		image_info info;
		while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			/* runtime_loader is not in its own list of loaded images */
			const char* leaf = strrchr(info.name, '/');
			if (strcmp(leaf != NULL ? leaf + 1 : info.name, "runtime_loader") != 0)
				sweep_image(&info);
		}
	} else if (argc == 3) {
		check_load_time_references();
		check_library(argv[1]);
		check_library(argv[2]);
	} else {
		fprintf(stderr, "usage: %s <gnu-hash lib> <sysv-hash lib>\n"
			"       %s sweep [<library> ...]\n", argv[0], argv[0]);
		return 2;
	}

	if (sFailures != 0) {
		printf("%d failures\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
