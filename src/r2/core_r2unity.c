/* r2unity - MIT - Copyright 2025-2026 - pancake */

#define R_LOG_ORIGIN "r2unity"

#include <r_core.h>
#include <r_lib.h>
#include "../lib/lib.h"

#define R2UNITY_NATIVE_TARGET_LIMIT 0x10000

// clang-format off
static const char *g_help_msg[] = {
	"Usage:", "r2unity[-subcmd]", " Unity IL2CPP analyzer",
	"r2unity", "", "show this help",
	"r2unity?", "", "show this help",
	"r2unity-A", "", "import classes and method flags (same as .r2unity-c*)",
	"r2unity-AA", "", "also import method comments, strings, native tables and interop",
	"r2unity-AAA", "", "also analyze native references (aar)",
	"r2unity-AAAA", "", "also perform native analysis (aaa)",
	"r2unity-c", "[*j]", "enumerate classes, inheritance, methods, and fields",
	"r2unity-D", "", "auto-detect companion files from current binary path",
	"r2unity-L", "", "open/select and map the IL2CPP native library",
	"r2unity-i", "[j]", "summary (metadata version, type/method counts)",
	"r2unity-s", "[*j]", "apply/list managed/native symbols as flags + comments",
	"r2unity-z", "[+j]", "list managed string literals (+ imports flags and string metadata)",
	"r2unity-P", "[+*j]", "list P/Invoke (managed -> native, + imports flags and comments)",
	"r2unity-R", "[+*j]", "list reverse-P/Invoke (native -> managed, + imports wrappers)",
	"r2unity-S", "[j]", "emit managed-assembly SBOM (text or JSON)", "Variables:", "", "",
	"r2unity.metadata", "", "path to global-metadata.dat",
	"r2unity.library", "", "path to IL2CPP native library",
	"r2unity.code_registration", "", "Il2CppCodeRegistration VA override/resolved VA",
	"r2unity.metadata_registration", "", "Il2CppMetadataRegistration VA override/resolved VA",
	"r2unity.force_heuristic", "", "force section-scan fallback",
	NULL
};
// clang-format on

static char *method_attrs_str(unsigned flags) {
	enum {
		MemberAccessMask = 0x0007,
		MdPrivate = 0x0001,
		MdFamANDAssem = 0x0002,
		MdAssembly = 0x0003,
		MdFamily = 0x0004,
		MdFamORAssem = 0x0005,
		MdPublic = 0x0006,
		MdStatic = 0x0010,
		MdFinal = 0x0020,
		MdVirtual = 0x0040,
		MdAbstract = 0x0400,
		MdPinvokeImpl = IL2CPP_METHOD_ATTRIBUTE_PINVOKE_IMPL
	};
	static const struct {
		unsigned bit;
		const char *name;
	} bits[] = {
		{ MdStatic, "static" },
		{ MdAbstract, "abstract" },
		{ MdVirtual, "virtual" },
		{ MdFinal, "final" },
		{ MdPinvokeImpl, "extern" },
};
	const char *vis = "";
	switch (flags & MemberAccessMask) {
	case MdPublic: vis = "public"; break;
	case MdFamily: vis = "protected"; break;
	case MdAssembly: vis = "internal"; break;
	case MdFamORAssem: vis = "protected internal"; break;
	case MdFamANDAssem: vis = "private protected"; break;
	case MdPrivate: vis = "private"; break;
	}
	RStrBuf *sb = r_strbuf_new (*vis? vis: "");
	for (size_t i = 0; i < sizeof (bits) / sizeof (bits[0]); i++) {
		if (flags & bits[i].bit) {
			r_strbuf_appendf (sb, "%s%s", r_strbuf_length (sb) > 0? " ": "", bits[i].name);
		}
	}
	return r_strbuf_drain (sb);
}

static const char *current_binary_path(RCore *core) {
	if (core && core->io && core->io->desc && core->io->desc->name) {
		return core->io->desc->name;
	}
	return NULL;
}

static ut64 flag_addr_prefixed(RCore *core, const char *prefix, const char *name) {
	char buf[256];
	int n = snprintf (buf, sizeof (buf), "%s%s", prefix, name);
	if (n > 0 && n < (int)sizeof (buf)) {
		RFlagItem *fi = r_flag_get (core->flags, buf);
		if (fi && fi->addr) {
			return fi->addr;
		}
	}
	if (*name != '_') {
		n = snprintf (buf, sizeof (buf), "%s_%s", prefix, name);
		if (n > 0 && n < (int)sizeof (buf)) {
			RFlagItem *fi = r_flag_get (core->flags, buf);
			return fi? fi->addr: 0;
		}
	}
	return 0;
}

static ut64 flag_addr_native_alias(RCore *core, const char *const *names) {
	static const char *const prefixes[] = {
		"",
		"sym.",
		"obj.",
		NULL
	};
	if (!core || !core->flags || !names) {
		return 0;
	}
	for (size_t i = 0; names[i]; i++) {
		for (size_t j = 0; prefixes[j]; j++) {
			ut64 addr = flag_addr_prefixed (core, prefixes[j], names[i]);
			if (addr) {
				return addr;
			}
		}
	}
	return 0;
}

static bool current_binary_matches_path(RCore *core, const char *path) {
	if (!path || !*path) {
		return true;
	}
	const char *cur = current_binary_path (core);
	if (!cur || !*cur) {
		return false;
	}
	if (!strcmp (cur, path)) {
		return true;
	}
	return !strcmp (r_file_basename (cur), r_file_basename (path));
}

static ut64 native_file_va(RBinFile *bf, ut64 addr) {
	// Flags and cached overrides are session VAs. Also accept original file VAs.
	if (addr && bf->bo->baddr_shift && r_bin_get_section_at (bf->bo, addr, true)) {
		return addr - (ut64)bf->bo->baddr_shift;
	}
	return addr;
}

static ut64 native_session_va(RBinFile *bf, ut64 addr) {
	return addr && addr != UT64_MAX? r_bin_file_get_vaddr (bf, 0, addr): 0;
}

static RBinFile *native_options_from_core(RCore *core, const char *path, R2UnityNativeOptions *opts) {
	memset (opts, 0, sizeof (*opts));
	opts->force_heuristic = r_config_get_b (core->config, "r2unity.force_heuristic");
	opts->code_registration_va = r_config_get_i (core->config, "r2unity.code_registration");
	opts->metadata_registration_va = r_config_get_i (core->config, "r2unity.metadata_registration");
	if (!opts->code_registration_va) {
		opts->code_registration_va = flag_addr_native_alias (core, r2unity_native_code_registration_names ());
	}
	if (!opts->metadata_registration_va) {
		opts->metadata_registration_va = flag_addr_native_alias (core, r2unity_native_metadata_registration_names ());
	}
	RBinFile *bf = r_bin_cur (core->bin);
	if (!bf || !bf->bo || !current_binary_matches_path (core, path)) {
		return NULL;
	}
	opts->code_registration_va = native_file_va (bf, opts->code_registration_va);
	opts->metadata_registration_va = native_file_va (bf, opts->metadata_registration_va);
	return bf;
}

static void rebase_native_result(RBinFile *bf, R2UnityMetadata *meta, R2UnityNativeResult *result) {
	if (!bf || !bf->bo->baddr_shift) {
		return;
	}
	result->code_registration_va = native_session_va (bf, result->code_registration_va);
	result->metadata_registration_va = native_session_va (bf, result->metadata_registration_va);
	result->method_pointers_va = native_session_va (bf, result->method_pointers_va);
	result->code_gen_modules_va = native_session_va (bf, result->code_gen_modules_va);
	for (size_t i = 0; i < R2U_NATIVE_TABLE_COUNT; i++) {
		result->tables[i].va = native_session_va (bf, result->tables[i].va);
	}
	if (result->method_ptrs) {
		size_t count = r2unity_metadata_section_count (meta, R2U_SEC_METHODS);
		for (size_t i = 0; i < count; i++) {
			result->method_ptrs[i] = native_session_va (bf, result->method_ptrs[i]);
		}
	}
}

static void native_result_to_config(RCore *core, const R2UnityNativeResult *result) {
	if (!core || !result) {
		return;
	}
	if (result->code_registration_va) {
		r_config_set_i (core->config, "r2unity.code_registration", result->code_registration_va);
	}
	if (result->metadata_registration_va) {
		r_config_set_i (core->config, "r2unity.metadata_registration", result->metadata_registration_va);
	}
}

static void pj_native_result(PJ *pj, const R2UnityNativeResult *result) {
	pj_ks (pj, "native_source", result? r2unity_native_source_name (result->source): "none");
	pj_kn (pj, "code_registration", result? result->code_registration_va: 0);
	pj_kn (pj, "metadata_registration", result? result->metadata_registration_va: 0);
	pj_kn (pj, "method_pointers", result? result->method_pointers_va: 0);
	pj_kn (pj, "code_gen_modules", result? result->code_gen_modules_va: 0);
	pj_ko (pj, "native_tables");
	for (R2UnityNativeTableId i = 0; i < R2U_NATIVE_TABLE_COUNT; i++) {
		const R2UnityNativeTable *table = result? &result->tables[i]: NULL;
		if (!table || !table->va) {
			continue;
		}
		pj_ko (pj, r2unity_native_table_name (i));
		pj_kn (pj, "count", table->count);
		pj_kn (pj, "va", table->va);
		pj_end (pj);
	}
	pj_end (pj);
}

static void print_native_result(RCore *core, const R2UnityNativeResult *result) {
	r_cons_printf (core->cons,
		"# native_source=%s code_registration=0x%" PFMT64x " metadata_registration=0x%" PFMT64x " method_pointers=0x%" PFMT64x " code_gen_modules=0x%" PFMT64x "\n",
		result? r2unity_native_source_name (result->source): "none",
		result? result->code_registration_va: 0,
		result? result->metadata_registration_va: 0,
		result? result->method_pointers_va: 0,
		result? result->code_gen_modules_va: 0);
}

static void native_flag(RCore *core, bool print, const char *name, ut64 addr, ut32 size) {
	if (print) {
		r_cons_printf (core->cons, "'@0x%08"PFMT64x"'f %s %u\n", addr, name, size);
	} else {
		r_flag_set (core->flags, name, addr, size);
	}
}

typedef struct {
	ut8 origin;
	const char *module;
	const char *object;
} MethodOwner;

typedef struct {
	HtUP *by_addr;
	MethodOwner *types;
	MethodOwner *images;
#if R2_ABIVERSION >= 212
	MethodOwner categories[R_ANAL_FCN_ORIGIN_RT + 1];
#endif
} MethodOwners;

#if R2_ABIVERSION >= 212
static ut8 assembly_origin(const char *image) {
	if (R_STR_ISNOTEMPTY (image) && r_str_endswith (image, ".dll")) {
		if (!strcmp (image, "Assembly-CSharp.dll") || !strcmp (image, "Assembly-UnityScript.dll")) {
			return R_ANAL_FCN_ORIGIN_APP;
		}
		if (!strcmp (image, "mscorlib.dll") || !strcmp (image, "netstandard.dll") ||
			!strcmp (image, "System.dll") || r_str_startswith (image, "System.") ||
			!strcmp (image, "UnityEngine.dll") || r_str_startswith (image, "UnityEngine.")) {
			return R_ANAL_FCN_ORIGIN_SYS;
		}
		if (!strcmp (image, "Newtonsoft.Json.dll") || !strcmp (image, "Unity.TextMeshPro.dll") ||
			!strcmp (image, "Google.Protobuf.dll")) {
			return R_ANAL_FCN_ORIGIN_LIB;
		}
	}
	return R_ANAL_FCN_ORIGIN_UNKNOWN;
}

// An IL2CPP body can back multiple methods. Keep conflicts until the end of the import.
static void collect_origins(RCore *core, const Il2CppTypeDefinition *types, MethodOwners *origins, R2UnityMetadata *meta, const ut64 *ptrs, const Il2CppMethodDefinition *methods, size_t count, size_t type_count, const int *type2img, const Il2CppImageDefinition *images, size_t nimages) {
	if (!origins || !ptrs || !methods || !type2img || !images || !nimages) {
		return;
	}
	MethodOwner *assemblies = R_NEWS0 (MethodOwner, nimages);
	MethodOwner *owners = R_NEWS0 (MethodOwner, type_count);
	if (!assemblies || !owners || !types) {
		free (assemblies);
		free (owners);
		return;
	}
	origins->by_addr = ht_up_new0 ();
	origins->types = owners;
	origins->images = assemblies;
	for (size_t i = 0; i < R_ARRAY_SIZE (origins->categories); i++) {
		origins->categories[i].origin = i;
	}
	for (size_t i = 0; i < nimages; i++) {
		const char *name = r2unity_string_at (meta, images[i].nameIndex);
		assemblies[i].origin = assembly_origin (name);
		assemblies[i].module = name? r_str_constpool_get (&core->anal->constpool, name): NULL;
	}
	for (size_t i = 0; i < type_count; i++) {
		int ii = type2img[i];
		if (ii >= 0 && (size_t)ii < nimages) {
			owners[i] = assemblies[ii];
#if R2_ABIVERSION >= 213
			char *name = r2unity_type_fullname (meta, &types[i], i, 0);
			if (name) {
				owners[i].object = r_str_constpool_get (&core->anal->constpool, name);
				free (name);
			}
#endif
		}
	}
	for (size_t i = 0; i < count; i++) {
		ut64 addr = ptrs[i];
		if (addr <= 0x1000 || addr == UT64_MAX) {
			continue;
		}
		const size_t type = methods[i].declaringType;
		MethodOwner *next = type < type_count? &owners[type]: &origins->categories[0];
		MethodOwner *prev = ht_up_find (origins->by_addr, addr, NULL);
		if (prev && prev != next) {
			// Share immutable type, image or category rows across method addresses.
			if (!next->module || prev->module != next->module) {
				next = &origins->categories[prev->origin == next->origin? next->origin: 0];
			} else if (prev->object != next->object) {
				next = &assemblies[type2img[type]];
			}
		}
		ht_up_update (origins->by_addr, addr, next);
	}
}
#endif

static void finish_origins(RCore *core, MethodOwners *origins) {
#if R2_ABIVERSION >= 212
	if (origins->by_addr) {
		RListIter *it;
		RAnalFunction *fcn;
		r_list_foreach (core->anal->fcns, it, fcn) {
			MethodOwner *owner = ht_up_find (origins->by_addr, fcn->addr, NULL);
			if (!owner) {
				continue;
			}
			if (!fcn->origin) {
				fcn->origin = owner->origin;
			}
#if R2_ABIVERSION >= 213
			if (!fcn->module && !fcn->object && owner->module) {
				r_anal_function_set_owner (fcn, owner->module, owner->object);
			}
#endif
		}
		ht_up_free (origins->by_addr);
		free (origins->types);
		free (origins->images);
	}
#else
	(void)core;
	(void)origins;
#endif
}

static void ensure_native_function(RCore *core, const char *name, ut64 addr, bool runtime) {
	RAnalFunction *fcn = r_anal_get_function_at (core->anal, addr);
	if (!fcn) {
		fcn = r_anal_create_function (core->anal, name, addr, R_ANAL_FCN_TYPE_FCN, NULL);
	}
#if R2_ABIVERSION >= 212
	if (runtime && fcn && !fcn->origin) {
		fcn->origin = R_ANAL_FCN_ORIGIN_RT;
	}
#else
	(void)runtime;
#endif
}

static void apply_native_tables(RCore *core, const char *path, const R2UnityNativeResult *result, bool print) {
	RBinFile *bf = current_binary_matches_path (core, path)? r_bin_cur (core->bin): NULL;
	int ptr_size = result->ptr_size == 4? 4: 8;
	for (R2UnityNativeTableId i = 0; i < R2U_NATIVE_TABLE_COUNT; i++) {
		const R2UnityNativeTable *table = &result->tables[i];
		if (!table->va) {
			continue;
		}
		const char *name = r2unity_native_table_name (i);
		ut32 size = (ut32)R_MIN ((ut64)UT32_MAX, R_MAX ((ut64)1, table->count * ptr_size));
		char flag[128];
		snprintf (flag, sizeof (flag), "r2unity.table.%s", name);
		native_flag (core, print, flag, table->va, size);
		ut64 count = R_MIN (table->count, (ut64)R2UNITY_NATIVE_TARGET_LIMIT);
		if (!bf || !bf->bo || i >= R2U_NATIVE_TABLE_INTEROP_DATA || !count) {
			continue;
		}
		ut64 file_va = table->va - (ut64)bf->bo->baddr_shift;
		ut64 *targets = r2unity_read_code_table_rbin (bf, file_va, count);
		if (!targets) {
			continue;
		}
		for (ut64 j = 0; j < count; j++) {
			ut64 addr = native_session_va (bf, targets[j]) & ~(ut64)1;
			if (addr <= 0x1000 || !r_io_is_valid_offset (core->io, addr, R_PERM_X)) {
				continue;
			}
			snprintf (flag, sizeof (flag), "sym.r2unity.%s.%" PFMT64u, name, j);
			native_flag (core, print, flag, addr, 1);
			if (print) {
				r_cons_printf (core->cons, "'@0x%08" PFMT64x "'af+ $$ %s\n", addr, flag);
			} else if (core->anal) {
				ensure_native_function (core, flag, addr, i != R2U_NATIVE_TABLE_GENERIC_METHOD_POINTERS);
			}
		}
		free (targets);
	}
}

/* Resolve (and on first use, cache into the eval vars) the metadata path for
 * the current session. Returns a pointer owned by the RConfig, or NULL. */
static const char *resolve_metadata_path(RCore *core) {
	const char *v = r_config_get (core->config, "r2unity.metadata");
	if (R_STR_ISNOTEMPTY (v)) {
		return v;
	}
	const char *bin = current_binary_path (core);
	if (!bin) {
		return NULL;
	}
	R2UnityPaths *p = r2unity_detect_paths (bin);
	if (!p) {
		return NULL;
	}
	if (p->metadata) {
		r_config_set (core->config, "r2unity.metadata", p->metadata);
	}
	if (p->il2cpp_binary) {
		r_config_set (core->config, "r2unity.library", p->il2cpp_binary);
	}
	r2unity_free_paths (p);
	v = r_config_get (core->config, "r2unity.metadata");
	return R_STR_ISNOTEMPTY (v)? v: NULL;
}

static const char *resolve_library_path(RCore *core) {
	const char *v = r_config_get (core->config, "r2unity.library");
	if (R_STR_ISNOTEMPTY (v)) {
		return v;
	}
	const char *bin = current_binary_path (core);
	if (!bin) {
		return NULL;
	}
	R2UnityPaths *p = r2unity_detect_paths (bin);
	if (!p) {
		return NULL;
	}
	if (p->il2cpp_binary) {
		r_config_set (core->config, "r2unity.library", p->il2cpp_binary);
	}
	if (p->metadata) {
		r_config_set (core->config, "r2unity.metadata", p->metadata);
	}
	r2unity_free_paths (p);
	v = r_config_get (core->config, "r2unity.library");
	return R_STR_ISNOTEMPTY (v)? v: NULL;
}

static int cmd_load_library(RCore *core) {
	const char *path = resolve_library_path (core);
	if (!path) {
		R_LOG_ERROR ("r2unity.library is not set. Run r2unity-D or set it manually");
		return 1;
	}
	// Multiple bin objects can share the same filename and fd after oba.
	RBinFile *current = r_bin_cur (core->bin);
	RBinFile *bf = current && current->file && !strcmp (current->file, path)
		? current: r_bin_file_find_by_name (core->bin, path);
	if (bf) {
		if ((bf != current && !r_core_bin_set_by_fd (core, bf->fd)) || !r_io_use_fd (core->io, bf->fd)) {
			return 1;
		}
	} else if (!current_binary_matches_path (core, path)) {
		RIODesc *desc = r_core_file_open (core, path, R_PERM_R, UT64_MAX);
		if (!desc || !r_core_bin_load (core, path, UT64_MAX)) {
			R_LOG_ERROR ("cannot load IL2CPP native library: %s", path);
			return 1;
		}
	}
	r_core_block_read (core);
	return 0;
}

static R2UnityMetadata *open_metadata(RCore *core, RBuffer **out_buf) {
	const char *path = resolve_metadata_path (core);
	if (!path) {
		R_LOG_ERROR ("r2unity.metadata is not set. Run r2unity-D or set it manually");
		return NULL;
	}
	RBuffer *buf = r2unity_buf_load (path);
	if (!buf) {
		R_LOG_ERROR ("cannot open metadata file: %s", path);
		return NULL;
	}
	R2UnityMetadata *meta = r2unity_parse_metadata (buf);
	if (!meta) {
		R_LOG_ERROR ("failed to parse metadata: %s", path);
		r_unref (buf);
		return NULL;
	}
	*out_buf = buf;
	return meta;
}

static void close_metadata(R2UnityMetadata *meta, RBuffer *buf) {
	if (meta) {
		r2unity_free_metadata (meta);
	}
	if (buf) {
		r_unref (buf);
	}
}

static void pj_string_or_null(PJ *pj, const char *key, const char *value) {
	if (value) {
		pj_ks (pj, key, value);
	} else {
		pj_knull (pj, key);
	}
}

/* ---------- r2unity-D (detect paths) ---------- */
static int cmd_detect(RCore *core, bool as_json) {
	const char *bin = current_binary_path (core);
	if (!bin) {
		R_LOG_ERROR ("no file currently loaded");
		return 1;
	}
	R2UnityPaths *p = r2unity_detect_paths (bin);
	if (!p) {
		R_LOG_WARN ("could not find global-metadata.dat companion for %s", bin);
		if (as_json) {
			PJ *pj = pj_new ();
			pj_o (pj);
			pj_kb (pj, "ok", false);
			pj_ks (pj, "input", bin);
			pj_end (pj);
			r_cons_println (core->cons, pj_string (pj));
			pj_free (pj);
		}
		return 1;
	}
	if (p->metadata) {
		r_config_set (core->config, "r2unity.metadata", p->metadata);
	}
	if (p->il2cpp_binary) {
		r_config_set (core->config, "r2unity.library", p->il2cpp_binary);
	} else {
		R_LOG_WARN ("could not find IL2CPP native library companion for %s", bin);
	}
	if (as_json) {
		PJ *pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_string_or_null (pj, "platform", p->platform);
		pj_string_or_null (pj, "main_executable", p->main_executable);
		pj_string_or_null (pj, "il2cpp_binary", p->il2cpp_binary);
		pj_string_or_null (pj, "metadata", p->metadata);
		pj_string_or_null (pj, "data_dir", p->data_dir);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	} else {
		r_cons_printf (core->cons, "platform:        %s\n", p->platform? p->platform: "-");
		r_cons_printf (core->cons, "main_executable: %s\n", p->main_executable? p->main_executable: "-");
		r_cons_printf (core->cons, "il2cpp_binary:   %s\n", p->il2cpp_binary? p->il2cpp_binary: "-");
		r_cons_printf (core->cons, "metadata:        %s\n", p->metadata? p->metadata: "-");
		r_cons_printf (core->cons, "data_dir:        %s\n", p->data_dir? p->data_dir: "-");
	}
	r2unity_free_paths (p);
	return 0;
}

/* ---------- r2unity-i (summary) ---------- */
static int cmd_info(RCore *core, bool as_json) {
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	size_t type_count = 0;
	Il2CppTypeDefinition *types = r2unity_get_type_definitions (meta, &type_count);
	size_t method_count = 0;
	Il2CppMethodDefinition *methods = r2unity_get_method_definitions (meta, &method_count);
	size_t img_count = 0;
	Il2CppImageDefinition *images = r2unity_get_images (meta, &img_count);
	size_t asm_count = 0;
	Il2CppAssemblyDefinition *asms = r2unity_get_assemblies (meta, &asm_count);

	if (as_json) {
		PJ *pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_ki (pj, "version", meta->version);
		pj_ks (pj, "unity_range", r2unity_unity_range_from_wire (meta->version));
		pj_kn (pj, "types", (ut64)type_count);
		pj_kn (pj, "methods", (ut64)method_count);
		pj_kn (pj, "images", (ut64)img_count);
		pj_kn (pj, "assemblies", (ut64)asm_count);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	} else {
		r_cons_printf (core->cons, "wire_version: %d (%s)\n", meta->version, r2unity_unity_range_from_wire (meta->version));
		r_cons_printf (core->cons, "types:        %zu\n", type_count);
		r_cons_printf (core->cons, "methods:      %zu\n", method_count);
		r_cons_printf (core->cons, "images:       %zu\n", img_count);
		r_cons_printf (core->cons, "assemblies:   %zu\n", asm_count);
	}

	R_FREE (types);
	R_FREE (methods);
	R_FREE (images);
	R_FREE (asms);
	close_metadata (meta, buf);
	return 0;
}

static bool find_method_pointers(RCore *core, R2UnityMetadata *meta, const char *path, R2UnityNativeResult *result) {
	R2UnityNativeOptions opts = { 0 };
	RBinFile *bf = native_options_from_core (core, path, &opts);
	bool ok = bf && r2unity_find_method_pointers_rbin (meta, core->bin, bf, &opts, result);
	if (!ok && path && *path) {
		ok = r2unity_find_method_pointers_simple (meta, path, &opts, result);
	}
	rebase_native_result (bf, meta, result);
	native_result_to_config (core, result);
	return ok;
}

static bool enrich_reverse_pinvokes_native(RCore *core, R2UnityMetadata *meta, const char *path, R2UnityInterop **items, size_t *count) {
	R2UnityNativeOptions opts = { 0 };
	RBinFile *bf = native_options_from_core (core, path, &opts);
	// A basename match alone may refer to a different build.
	char *current = bf && bf->file? r_file_abspath (bf->file): NULL;
	char *requested = current && path? r_file_abspath (path): NULL;
	bool ok = requested && !strcmp (current, requested)
		&& r2unity_enrich_reverse_pinvokes_native_rbin (meta, core->bin, bf, &opts, items, count);
	free (requested);
	free (current);
	if (!ok && path && *path) {
		ok = r2unity_enrich_reverse_pinvokes_native (meta, path, &opts, items, count);
	}
	if (ok && bf && bf->bo->baddr_shift) {
		for (size_t i = 0; i < *count; i++) {
			(*items)[i].wrapper_va = native_session_va (bf, (*items)[i].wrapper_va);
		}
	}
	return ok;
}

static char *type_name_from_index(R2UnityMetadata *meta, const Il2CppTypeDefinition *types, size_t type_count, int32_t type_index, bool fallback) {
	return r2unity_type_name_from_index (meta, types, type_count, type_index, fallback);
}

static char *r2_ic_name(const char *prefix, const char *name, size_t index, bool append_index) {
	char *out = R_STR_ISNOTEMPTY (name)
		? (append_index? r_str_newf ("%s_%zu", name, index): r_str_newf ("%s", name))
		: r_str_newf ("%s_%zu", prefix, index);
	if (out) {
		r_name_filter (out, -1);
	}
	for (char *p = out; p && *p; p++) {
		if (*p == '.' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			*p = '_';
		}
	}
	if (R_STR_ISEMPTY (out)) {
		R_FREE (out);
		return r_str_newf ("%s_%zu", prefix, index);
	}
	return out;
}

static void pj_hex(PJ *pj, const char *key, ut64 value, int width) {
	char hex[64];
	snprintf (hex, sizeof (hex), "0x%0*" PFMT64x, width, value);
	pj_ks (pj, key, hex);
}

static void emit_class_text(RCore *core,
	R2UnityMetadata *meta,
	const Il2CppTypeDefinition *types,
	size_t type_count,
	const Il2CppMethodDefinition *methods,
	size_t method_count,
	const Il2CppFieldDefinition *fields,
	size_t field_count,
	const int32_t *interfaces,
	size_t interface_count,
	size_t type_index) {
	r_strf_buffer (32);
	const Il2CppTypeDefinition *td = &types[type_index];
	char *name = r2unity_type_fullname (meta, td, type_index, R2U_NAME_FALLBACK_TYPE);
	char *base = type_name_from_index (meta, types, type_count, td->parentIndex, true);
	r_cons_printf (core->cons, "class %zu %s", type_index, name? name: "-");
	if (base) {
		r_cons_printf (core->cons, " : %s", base);
	}
	if (interfaces && td->interfaces_count > 0 && td->interfacesStart >= 0) {
		bool first = true;
		for (size_t k = 0; k < td->interfaces_count && (size_t)(td->interfacesStart + k) < interface_count; k++) {
			char *iname = type_name_from_index (meta, types, type_count, interfaces[td->interfacesStart + k], true);
			if (iname) {
				r_cons_printf (core->cons, "%s%s", first? " implements ": ", ", iname);
				first = false;
			}
			free (iname);
		}
	}
	r_cons_printf (core->cons, " token=0x%08x fields=%u methods=%u\n", td->token, (unsigned)td->field_count, (unsigned)td->method_count);

	int fstart = td->fieldStart;
	for (int k = 0; fields && k < td->field_count && fstart >= 0 && (size_t)(fstart + k) < field_count; k++) {
		size_t fi = (size_t)(fstart + k);
		const char *fname = r2unity_string_at (meta, fields[fi].nameIndex);
		char *ftype = type_name_from_index (meta, types, type_count, fields[fi].typeIndex, true);
		r_cons_printf (core->cons, "  field  %zu %s %s token=0x%08x type_index=%d\n",
			fi,
			ftype? ftype: "-",
			fname? fname: r_strf ("field.%zu", fi),
			fields[fi].token,
			fields[fi].typeIndex);
		free (ftype);
	}

	int mstart = td->methodStart;
	for (int k = 0; methods && k < td->method_count && mstart >= 0 && (size_t)(mstart + k) < method_count; k++) {
		size_t mi = (size_t)(mstart + k);
		const char *mname = r2unity_string_at (meta, methods[mi].nameIndex);
		char *attrs = method_attrs_str (methods[mi].flags);
		r_cons_printf (core->cons, "  method %zu %s%s%s(%u) token=0x%08x flags=0x%04x\n",
			mi,
			attrs && *attrs? attrs: "",
			attrs && *attrs? " ": "",
			mname? mname: r_strf ("method.%zu", mi),
			(unsigned)methods[mi].parameterCount,
			methods[mi].token,
			methods[mi].flags);
		free (attrs);
	}
	free (base);
	free (name);
}

static void emit_class_json(PJ *pj,
	R2UnityMetadata *meta,
	const Il2CppTypeDefinition *types,
	size_t type_count,
	const Il2CppMethodDefinition *methods,
	size_t method_count,
	const Il2CppFieldDefinition *fields,
	size_t field_count,
	const int32_t *interfaces,
	size_t interface_count,
	const ut64 *method_ptrs,
	bool has_ptrs,
	const char *image,
	size_t type_index) {
	r_strf_buffer (32);
	const Il2CppTypeDefinition *td = &types[type_index];
	char *name = r2unity_type_fullname (meta, td, type_index, R2U_NAME_FALLBACK_TYPE);
	const char *ns = r2unity_string_at (meta, td->namespaceIndex);
	const char *short_name = r2unity_string_at (meta, td->nameIndex);
	char *base = type_name_from_index (meta, types, type_count, td->parentIndex, true);
	pj_o (pj);
	pj_kn (pj, "index", (ut64)type_index);
	pj_string_or_null (pj, "name", name);
	pj_string_or_null (pj, "namespace", ns);
	pj_string_or_null (pj, "short_name", short_name);
	pj_string_or_null (pj, "image", image);
	pj_string_or_null (pj, "base", base);
	pj_ki (pj, "base_type_index", td->parentIndex);
	pj_hex (pj, "flags", td->flags, 8);
	pj_hex (pj, "token", td->token, 8);

	pj_ka (pj, "interfaces");
	if (interfaces && td->interfaces_count > 0 && td->interfacesStart >= 0) {
		for (size_t k = 0; k < td->interfaces_count && (size_t)(td->interfacesStart + k) < interface_count; k++) {
			int32_t idx = interfaces[td->interfacesStart + k];
			char *iname = type_name_from_index (meta, types, type_count, idx, true);
			pj_o (pj);
			pj_ki (pj, "type_index", idx);
			pj_string_or_null (pj, "name", iname);
			pj_end (pj);
			free (iname);
		}
	}
	pj_end (pj);

	pj_ka (pj, "fields");
	int fstart = td->fieldStart;
	for (int k = 0; fields && k < td->field_count && fstart >= 0 && (size_t)(fstart + k) < field_count; k++) {
		size_t fi = (size_t)(fstart + k);
		const char *fname = r2unity_string_at (meta, fields[fi].nameIndex);
		char *ftype = type_name_from_index (meta, types, type_count, fields[fi].typeIndex, true);
		pj_o (pj);
		pj_kn (pj, "index", (ut64)fi);
		pj_ks (pj, "name", fname? fname: r_strf ("field.%zu", fi));
		pj_ki (pj, "type_index", fields[fi].typeIndex);
		pj_string_or_null (pj, "type", ftype);
		pj_hex (pj, "token", fields[fi].token, 8);
		pj_end (pj);
		free (ftype);
	}
	pj_end (pj);

	pj_ka (pj, "methods");
	int mstart = td->methodStart;
	for (int k = 0; methods && k < td->method_count && mstart >= 0 && (size_t)(mstart + k) < method_count; k++) {
		size_t mi = (size_t)(mstart + k);
		const char *mname = r2unity_string_at (meta, methods[mi].nameIndex);
		char *fullname = r2unity_method_fullname (meta, &methods[mi], td, type_index, R2U_NAME_WITH_PARAMS | R2U_NAME_FALLBACK_TYPE);
		char *attrs = method_attrs_str (methods[mi].flags);
		ut64 addr = (has_ptrs && method_ptrs)? method_ptrs[mi]: 0;
		pj_o (pj);
		pj_kn (pj, "index", (ut64)mi);
		pj_ks (pj, "name", mname? mname: r_strf ("method.%zu", mi));
		pj_string_or_null (pj, "full_name", fullname);
		pj_kn (pj, "parameter_count", (ut64)methods[mi].parameterCount);
		pj_kn (pj, "addr", addr);
		pj_hex (pj, "token", methods[mi].token, 8);
		pj_hex (pj, "flags", methods[mi].flags, 4);
		pj_hex (pj, "iflags", methods[mi].iflags, 4);
		pj_string_or_null (pj, "attrs", (attrs && *attrs)? attrs: NULL);
		pj_end (pj);
		free (attrs);
		free (fullname);
	}
	pj_end (pj);
	pj_end (pj);
	free (base);
	free (name);
}

typedef struct {
	RBinFile *bf;
	HtPP *existing;
	RBinLanguage lang;
} ClassImport;

static void class_import_init(ClassImport *ctx, RCore *core) {
#ifndef R_BIN_ATTR_FIXED_VADDR
	static bool warned;
	if (!warned) {
		R_LOG_WARN ("radare2 %s lacks fixed class addresses. Update radare2 and r2unity for accurate rebased imports", R2_VERSION);
		warned = true;
	}
#endif
	ctx->bf = r_bin_cur (core->bin);
	if (!ctx->bf || !ctx->bf->bo || !ctx->bf->bo->classes || !ctx->bf->bo->classes_ht) {
		return;
	}
	ctx->lang = r_bin_lang_fromstring (r_config_get (core->config, "bin.lang"));
	// bin.filter may have changed the displayed names since classes_ht was built.
	ctx->existing = ht_pp_new0 ();
	if (ctx->existing) {
		RListIter *iter;
		RBinClass *klass;
		r_list_foreach (ctx->bf->bo->classes, iter, klass) {
			const char *name = r_bin_name_tostring (klass->name);
			if (name) {
				ht_pp_insert (ctx->existing, name, klass);
			}
		}
	}
}

static void class_command(RCore *core, ClassImport *ctx, ut64 addr, const char *fmt, ...) {
	va_list ap;
	va_start (ap, fmt);
	char *cmd = r_str_newvf (fmt, ap);
	va_end (ap);
	if (cmd) {
		if (ctx) {
			r_core_call_at (core, addr, cmd);
		} else {
			r_cons_printf (core->cons, "'@0x%" PFMT64x "'%s\n", addr, cmd);
		}
		free (cmd);
	}
}

static void class_fixed_addr(RBinAttr *attr) {
#ifdef R_BIN_ATTR_REBASED_VADDR
	attr->flags &= ~R_BIN_ATTR_REBASED_VADDR;
#endif
#ifdef R_BIN_ATTR_FIXED_VADDR
	attr->flags |= R_BIN_ATTR_FIXED_VADDR;
#else
	(void)attr;
#endif
}

// Match ic+ without parsing and seeking for every member. Leave names with
// inheritance syntax and binaries without a class index to the command.
static RBinClass *import_class(ClassImport *ctx, const char *name) {
	if (!ctx || !ctx->existing || !name || strchr (name, ':')) {
		return NULL;
	}
	RBinClass *klass = ht_pp_find (ctx->existing, name, NULL);
	if (!klass) {
		klass = r_bin_file_add_class (ctx->bf, name, NULL, 0);
		if (!klass) {
			return NULL;
		}
		klass->origin = R_BIN_CLASS_ORIGIN_USER;
		klass->attr.lang = ctx->lang;
		ht_pp_insert (ctx->existing, name, klass);
	}
	klass->addr = 0;
	class_fixed_addr (&klass->attr);
	return klass;
}

static void import_super(RCore *core, ClassImport *ctx, RBinClass *klass, const char *name, const char *parent) {
	if (!klass || !parent || *parent == ':') {
		class_command (core, ctx, 0, "ic+ %s:%s", name, parent);
		return;
	}
	RListIter *iter;
	RBinName *super;
	r_list_foreach (klass->super, iter, super) {
		if (r_str_eq (r_bin_name_tostring (super), parent)) {
			return;
		}
	}
	if (!klass->super) {
		klass->super = r_list_newf ((RListFree)r_bin_name_free);
	}
	r_list_append (klass->super, r_bin_name_new (parent));
}

static void import_method(ClassImport *ctx, RBinClass *klass, const char *name, ut64 addr) {
	RBinSymbol *method = RVecRBinSymbol_emplace_back (&klass->methods);
	if (!method) {
		return;
	}
	// The address cache can point into a vector that just moved.
	if (ctx->bf->bo->addr2klassmethod) {
		ht_up_free (ctx->bf->bo->addr2klassmethod);
		ctx->bf->bo->addr2klassmethod = NULL;
	}
	memset (method, 0, sizeof (*method));
	method->name = r_bin_name_new (name);
	method->paddr = method->vaddr = addr;
	class_fixed_addr (&method->attr);
	method->attr.lang = ctx->lang;
}

static void import_field(ClassImport *ctx, RBinClass *klass, const char *name, const char *type) {
	RBinField *field = NULL, *existing;
	R_VEC_FOREACH (&klass->fields, existing) {
		if (r_str_eq (r_bin_name_tostring (existing->name), name)) {
			field = existing;
			break;
		}
	}
	if (!field) {
		field = RVecRBinField_emplace_back (&klass->fields);
		if (!field) {
			return;
		}
		memset (field, 0, sizeof (*field));
		field->name = r_bin_name_new (name);
		class_fixed_addr (&field->attr);
		field->attr.kind = R_BIN_FIELD_KIND_FIELD;
		field->attr.lang = ctx->lang;
	}
	// A qualified type (including type_index.N) cannot be an ic+ attribute.
	char *rest = strchr (type, '.') && !strpbrk (type, " =")
		? strdup (type): r_bin_attr_update (&field->attr, type);
	if (rest) {
		r_bin_name_free (field->type);
		field->type = r_bin_name_new_from (rest);
	}
}

static void emit_class_r2(RCore *core, ClassImport *ctx,
	R2UnityMetadata *meta,
	const Il2CppTypeDefinition *types,
	size_t type_count,
	const Il2CppMethodDefinition *methods,
	size_t method_count,
	const Il2CppFieldDefinition *fields,
	size_t field_count,
	const int32_t *interfaces,
	size_t interface_count,
	const ut64 *method_ptrs,
	bool has_ptrs,
	size_t type_index) {
	r_strf_buffer (32);
	const Il2CppTypeDefinition *td = &types[type_index];
	char *name = r2unity_type_fullname (meta, td, type_index, R2U_NAME_FALLBACK_TYPE);
	char *r2klass = r2_ic_name ("type", name, type_index, false);
	char *base = type_name_from_index (meta, types, type_count, td->parentIndex, false);
	RBinClass *klass = import_class (ctx, r2klass);
	if (!ctx) {
		if (base) {
			r_cons_printf (core->cons, "# class %s : %s\n", name? name: r2klass, base);
		} else {
			r_cons_printf (core->cons, "# class %s\n", name? name: r2klass);
		}
	}
	if (!klass) {
		class_command (core, ctx, 0, "ic+ %s", r2klass);
	}
	if (base) {
		char *r2base = r2_ic_name ("type", base, 0, false);
		import_super (core, ctx, klass, r2klass, r2base);
		free (r2base);
	}
	free (base);
	if (interfaces && td->interfaces_count > 0 && td->interfacesStart >= 0) {
		for (size_t k = 0; k < td->interfaces_count && (size_t)(td->interfacesStart + k) < interface_count; k++) {
			char *iname = type_name_from_index (meta, types, type_count, interfaces[td->interfacesStart + k], false);
			if (iname) {
				char *r2iface = r2_ic_name ("type", iname, 0, false);
				import_super (core, ctx, klass, r2klass, r2iface);
				free (r2iface);
			}
			free (iname);
		}
	}

	// The row suffix makes the incoming method names unique. Only members
	// already present before this type was imported can collide.
	bool has_methods = klass && !RVecRBinSymbol_empty (&klass->methods);
	HtPP *previous = has_methods? ht_pp_new0 (): NULL;
	if (previous) {
		RBinSymbol *m;
		R_VEC_FOREACH (&klass->methods, m) {
			const char *key = r_bin_name_tostring2 (m->name, 'o');
			if (key) {
				ht_pp_insert (previous, key, klass);
			}
		}
	}
	int mstart = td->methodStart;
	for (int k = 0; methods && k < td->method_count && mstart >= 0 && (size_t)(mstart + k) < method_count; k++) {
		size_t mi = (size_t)(mstart + k);
		ut64 addr = (has_ptrs && method_ptrs)? method_ptrs[mi]: 0;
		addr = addr > 0x1000? addr: 0;
		const char *mname = r2unity_string_at (meta, methods[mi].nameIndex);
		char *r2meth = r2_ic_name ("method", mname? mname: r_strf ("method.%zu", mi), mi, true);
		if (!klass || (has_methods && !previous)) {
			class_command (core, ctx, addr, "ic+ %s.%s", r2klass, r2meth);
		} else if (!previous || !ht_pp_find (previous, r2meth, NULL)) {
			import_method (ctx, klass, r2meth, addr);
		}
		if (addr && ctx) {
			char *flag = r_str_newf ("sym.unity.%s.%s", r2klass, r2meth);
			if (flag) {
				r_flag_set (core->flags, flag, addr, 1);
				free (flag);
			}
		} else if (addr) {
			r_cons_printf (core->cons, "'@0x%" PFMT64x "'f sym.unity.%s.%s 1\n", addr, r2klass, r2meth);
		}
		free (r2meth);
	}
	if (previous) {
		ht_pp_free (previous);
	}

	int fstart = td->fieldStart;
	for (int k = 0; fields && k < td->field_count && fstart >= 0 && (size_t)(fstart + k) < field_count; k++) {
		size_t fi = (size_t)(fstart + k);
		const char *fname = r2unity_string_at (meta, fields[fi].nameIndex);
		char *r2field = r2_ic_name ("field", fname? fname: r_strf ("field.%zu", fi), fi, false);
		char *ftype = type_name_from_index (meta, types, type_count, fields[fi].typeIndex, true);
		if (klass) {
			import_field (ctx, klass, r2field, ftype? ftype: "unknown");
		} else {
			class_command (core, ctx, 0, "ic+ %s..%s %s", r2klass, r2field, ftype? ftype: "unknown");
		}
		free (ftype);
		free (r2field);
	}
	free (r2klass);
	free (name);
}

static int cmd_classes(RCore *core, char mode, MethodOwners *origins) {
#if R2_ABIVERSION < 212
	(void)origins;
#endif
	int status = 0;
	const char *metadata_path = resolve_metadata_path (core);
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	size_t type_count = 0;
	Il2CppTypeDefinition *types = r2unity_get_type_definitions (meta, &type_count);
	if (!types) {
		R_LOG_ERROR ("unable to decode type definitions");
		close_metadata (meta, buf);
		return 1;
	}
	size_t method_count = 0;
	Il2CppMethodDefinition *methods = r2unity_get_method_definitions (meta, &method_count);
	size_t field_count = 0;
	Il2CppFieldDefinition *fields = r2unity_get_field_definitions (meta, &field_count);
	size_t interface_count = 0;
	int32_t *interfaces = r2unity_get_type_index_table (meta, R2U_SEC_INTERFACES, &interface_count);

	R2UnityNativeResult native_result = { 0 };
	ut64 *method_ptrs = NULL;
	bool has_ptrs = false;
	const char *lib = resolve_library_path (core);
	if (lib && *lib) {
		has_ptrs = find_method_pointers (core, meta, lib, &native_result);
		method_ptrs = native_result.method_ptrs;
	}

	if (mode == 'j') {
		PJ *pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_ki (pj, "version", meta->version);
		pj_ks (pj, "unity_range", r2unity_unity_range_from_wire (meta->version));
		pj_kb (pj, "has_ptrs", has_ptrs);
		pj_native_result (pj, &native_result);
		pj_kn (pj, "types", (ut64)type_count);
		pj_kn (pj, "methods", (ut64)method_count);
		pj_kn (pj, "fields", (ut64)field_count);
		pj_ka (pj, "classes");
		size_t image_count = 0;
		Il2CppImageDefinition *images = r2unity_get_images (meta, &image_count);
		int *type2img = r2unity_build_type_image_map (images, image_count, type_count);
		for (size_t i = 0; i < type_count; i++) {
			// the assembly of each class, e.g. Assembly-CSharp.dll
			const int ii = type2img? type2img[i]: -1;
			const char *image = ii >= 0? r2unity_string_at (meta, images[ii].nameIndex): NULL;
			emit_class_json (pj, meta, types, type_count, methods, method_count, fields, field_count, interfaces, interface_count, method_ptrs, has_ptrs, image, i);
		}
		R_FREE (type2img);
		R_FREE (images);
		pj_end (pj);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	} else if (mode == '*' || mode == 'A') {
		ClassImport ctx = { 0 };
		if (mode == 'A') {
			if (has_ptrs && cmd_load_library (core)) {
				status = 1;
			} else {
				class_import_init (&ctx, core);
#if R2_ABIVERSION >= 212
				if (origins && has_ptrs && method_ptrs && methods && !r_list_empty (core->anal->fcns)) {
					size_t n = 0;
					Il2CppImageDefinition *images = r2unity_get_images (meta, &n);
					int *map = r2unity_build_type_image_map (images, n, type_count);
					collect_origins (core, types, origins, meta, method_ptrs, methods, method_count, type_count, map, images, n);
					free (map);
					free (images);
				}
#endif
			}
		} else {
			r_cons_println (core->cons, "# r2 script generated by r2unity-c");
			r_cons_printf (core->cons, "# Input file: %s\n", metadata_path && *metadata_path? metadata_path: "-");
			print_native_result (core, &native_result);
			if (has_ptrs) {
				r_cons_println (core->cons, "r2unity-L");
			} else {
				r_cons_println (core->cons, "# Method addresses default to 0; run r2unity-D or set r2unity.library to recover native addresses.");
			}
		}
		for (size_t i = 0; !status && i < type_count; i++) {
			if (mode == 'A' && r_cons_is_breaked (core->cons)) {
				status = 1;
				break;
			}
			emit_class_r2 (core, mode == 'A'? &ctx: NULL, meta, types, type_count, methods, method_count, fields, field_count, interfaces, interface_count, method_ptrs, has_ptrs, i);
		}
		if (ctx.existing) {
			ht_pp_free (ctx.existing);
		}
	} else {
		r_cons_printf (core->cons, "# classes from %s\n", metadata_path && *metadata_path? metadata_path: "-");
		r_cons_printf (core->cons, "# wire_version=%d (%s) types=%zu methods=%zu fields=%zu\n",
			meta->version,
			r2unity_unity_range_from_wire (meta->version),
			type_count,
			method_count,
			field_count);
		for (size_t i = 0; i < type_count; i++) {
			emit_class_text (core, meta, types, type_count, methods, method_count, fields, field_count, interfaces, interface_count, i);
		}
	}

	r2unity_native_result_fini (&native_result);
	R_FREE (interfaces);
	R_FREE (fields);
	R_FREE (methods);
	R_FREE (types);
	close_metadata (meta, buf);
	return status;
}

/* ---------- r2unity-s (methods) ---------- */
static int cmd_symbols(RCore *core, char mode, MethodOwners *origins) {
#if R2_ABIVERSION < 212
	(void)origins;
#endif
	/* mode: 0 = apply to r2 session, '*' = print r2 commands, 'j' = JSON */
	const char *lib = resolve_library_path (core);
	if (!lib) {
		R_LOG_ERROR ("r2unity.library is not set. Run r2unity-D or set it manually");
		return 1;
	}
	if (!mode && cmd_load_library (core)) {
		return 1;
	}
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	size_t type_count = 0;
	Il2CppTypeDefinition *types = r2unity_get_type_definitions (meta, &type_count);
	size_t method_count = 0;
	Il2CppMethodDefinition *methods = r2unity_get_method_definitions (meta, &method_count);
	size_t parameter_count = 0;
	Il2CppParameterDefinition *parameters = r2unity_get_parameter_definitions (meta, &parameter_count);
	size_t img_count = 0;
	Il2CppImageDefinition *images = r2unity_get_images (meta, &img_count);

	R2UnityNativeResult native_result = { 0 };
	bool has_ptrs = find_method_pointers (core, meta, lib, &native_result);
	ut64 *method_ptrs = native_result.method_ptrs;

	int *type2img = r2unity_build_type_image_map (images, img_count, type_count);

	PJ *pj = NULL;
	if (mode == 'j') {
		pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_ki (pj, "version", meta->version);
		pj_kb (pj, "has_ptrs", has_ptrs);
		pj_native_result (pj, &native_result);
		pj_ka (pj, "methods");
	} else if (mode == '*') {
		print_native_result (core, &native_result);
		if (has_ptrs) {
			r_cons_println (core->cons, "r2unity-L");
		}
	}

	if (mode != 'j') {
		apply_native_tables (core, lib, &native_result, mode == '*');
	}
#if R2_ABIVERSION >= 212
	if (origins && has_ptrs) {
		collect_origins (core, types, origins, meta, method_ptrs, methods, method_count, type_count, type2img, images, img_count);
	}
#endif
	ut64 applied = 0, listed = 0;
	for (size_t j = 0; j < method_count; j++) {
		Il2CppMethodDefinition *m = &methods[j];
		ut64 addr = (has_ptrs && method_ptrs)? method_ptrs[j]: 0;
		if (mode != 'j' && addr <= 0x1000) {
			continue;
		}
		const Il2CppTypeDefinition *td = NULL;
		size_t type_idx = 0;
		if (m->declaringType >= 0 && (size_t)m->declaringType < type_count) {
			type_idx = (size_t)m->declaringType;
			td = &types[m->declaringType];
		}
		const Il2CppImageDefinition *img = NULL;
		int ii = r2unity_image_index_for_method (type2img, type_count, m);
		if (ii >= 0 && (size_t)ii < img_count) {
			img = &images[ii];
		}
		char *fullname = r2unity_method_fullname (meta, m, td, type_idx, R2U_NAME_WITH_PARAMS);
		if (!fullname) {
			continue;
		}
		char *signature = r2unity_method_signature (meta, m, td, type_idx,
			types, type_count, parameters, parameter_count, true);
		const char *imgname = img? r2unity_string_at (meta, img->nameIndex): NULL;
		char flag_buf[1024];
		if (imgname && *imgname) {
			snprintf (flag_buf, sizeof (flag_buf), "sym.unity.%s.%s.%zu", imgname, fullname, j);
		} else {
			snprintf (flag_buf, sizeof (flag_buf), "sym.unity.%s.%zu", fullname, j);
		}
		r_name_filter (flag_buf, -1);

		char *attrs = method_attrs_str (m->flags);

		if (mode == 'j') {
			char *return_type = r2unity_type_name_from_index (meta, types, type_count,
				m->returnType, true);
			pj_o (pj);
			pj_ks (pj, "name", fullname);
			pj_kn (pj, "index", (ut64)j);
			pj_hex (pj, "token", m->token, 8);
			pj_string_or_null (pj, "signature", signature);
			pj_string_or_null (pj, "return_type", return_type);
			free (return_type);
			pj_kb (pj, "static", (m->flags & 0x0010) != 0);
			pj_ka (pj, "parameters");
			for (size_t k = 0; k < m->parameterCount; k++) {
				st64 pi = (st64)m->parameterStart + (st64)k;
				const Il2CppParameterDefinition *parameter = pi >= 0 && (ut64)pi < parameter_count
					? &parameters[pi]: NULL;
				const char *parameter_name = parameter? r2unity_string_at (meta, parameter->nameIndex): NULL;
				char *parameter_type = parameter
					? r2unity_type_name_from_index (meta, types, type_count, parameter->typeIndex, true)
					: NULL;
				pj_o (pj);
				pj_kn (pj, "index", k);
				if (parameter) {
					pj_ki (pj, "type_index", parameter->typeIndex);
					pj_hex (pj, "token", parameter->token, 8);
				}
				pj_string_or_null (pj, "name", parameter_name);
				pj_string_or_null (pj, "type", parameter_type);
				pj_end (pj);
				free (parameter_type);
			}
			pj_end (pj);
			pj_ks (pj, "flag", flag_buf);
			if (imgname) {
				pj_ks (pj, "image", imgname);
			}
			pj_kn (pj, "addr", addr);
			if (*attrs) {
				pj_ks (pj, "attrs", attrs);
			}
			pj_end (pj);
		} else if (mode == '*') {
			r_cons_printf (core->cons, "'@0x%" PFMT64x "'f %s\n", addr, flag_buf);
			if (imgname && *imgname) {
				r_cons_printf (core->cons, "'@0x%" PFMT64x "'CCu Method: [%s]%s%s %s\n", addr, imgname, *attrs? " ": "", attrs, signature? signature: fullname);
			} else if (*attrs) {
				r_cons_printf (core->cons, "'@0x%" PFMT64x "'CCu Method: %s %s\n", addr, attrs, signature? signature: fullname);
			} else {
				r_cons_printf (core->cons, "'@0x%" PFMT64x "'CCu Method: %s\n", addr, signature? signature: fullname);
			}
			listed++;
		} else {
			/* apply to r2 session */
			r_flag_set (core->flags, flag_buf, addr, 1);
			char *comment = NULL;
			if (imgname && *imgname) {
				comment = r_str_newf ("Method: [%s]%s%s %s",
					imgname,
					*attrs? " ": "",
					attrs,
					signature? signature: fullname);
			} else if (*attrs) {
				comment = r_str_newf ("Method: %s %s", attrs, signature? signature: fullname);
			} else {
				comment = r_str_newf ("Method: %s", signature? signature: fullname);
			}
			if (comment) {
				r_meta_set_string (core->anal, R_META_TYPE_COMMENT, addr, comment);
				free (comment);
			}
			applied++;
		}

		free (attrs);
		free (signature);
		free (fullname);
	}

	if (mode == 'j') {
		pj_end (pj);
		pj_kn (pj, "applied", applied);
		pj_kn (pj, "listed", listed);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	} else if (mode == 0) {
		R_LOG_INFO ("r2unity: applied %" PFMT64u " method symbols from %s",
			applied,
			lib);
	}

	r2unity_native_result_fini (&native_result);
	R_FREE (type2img);
	R_FREE (images);
	R_FREE (parameters);
	R_FREE (methods);
	R_FREE (types);
	close_metadata (meta, buf);
	return 0;
}

/* ---------- r2unity-z (string literals) ---------- */
static bool map_metadata(RCore *core, ut64 size, ut64 *base) {
	const char *path = resolve_metadata_path (core);
	RIODesc *desc = r_io_desc_get_byuri (core->io, path);
	if (desc) {
		RList *maps = r_io_map_get_by_fd (core->io, desc->fd);
		RListIter *iter;
		RIOMap *map;
		r_list_foreach (maps, iter, map) {
			if (!map->delta && r_itv_size (map->itv) >= size
					&& r_io_map_get_at (core->io, r_io_map_begin (map)) == map) {
				*base = r_io_map_begin (map);
				r_list_free (maps);
				return true;
			}
		}
		r_list_free (maps);
	}
	*base = 0;
	if (!r_io_map_locate (core->io, base, size, 0x1000)) {
		R_LOG_ERROR ("cannot find space to map metadata");
		return false;
	}
	int fd = r_io_fd_get_current (core->io);
	bool opened = !desc;
	if (opened) {
		desc = r_io_open_nomap (core->io, path, R_PERM_R, 0);
		r_io_use_fd (core->io, fd);
	}
	RIOMap *map = desc? r_io_map_add (core->io, desc->fd, R_PERM_R, 0, *base, size): NULL;
	if (!map) {
		if (opened && desc) {
			r_io_desc_close (desc);
		}
		R_LOG_ERROR ("cannot map metadata: %s", path);
		return false;
	}
	r_io_map_set_name (map, "r2unity.metadata");
	return true;
}

static int cmd_strings(RCore *core, char mode) {
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	size_t count = 0;
	Il2CppStringLiteral *lits = r2unity_get_string_literals (meta, &count);
	if (!lits) {
		if (mode != '+') {
			R_LOG_ERROR ("no string literals found");
		}
		close_metadata (meta, buf);
		return mode == '+'? 0: 1;
	}
	ut64 base = 0;
	if (mode == '+') {
		if (!map_metadata (core, r_buf_size (buf), &base)) {
			R_FREE (lits);
			close_metadata (meta, buf);
			return 1;
		}
		r_flag_set (core->flags, "r2unity.metadata", base, r_buf_size (buf));
	}
	PJ *pj = NULL;
	if (mode == 'j') {
		pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_kn (pj, "count", (ut64)count);
		pj_ka (pj, "strings");
	} else if (mode != '+') {
		r_cons_printf (core->cons, "# managed string literals (count=%zu)\n", count);
		r_cons_printf (core->cons, "# idx\tdata_off\tlen\ttext\n");
	}
	for (size_t i = 0; i < count; i++) {
		ut8 *bytes = NULL;
		size_t len = 0;
		ut64 data_off = (ut64)meta->stringLiteralDataOffset + lits[i].dataIndex;
		if (lits[i].dataIndex > (ut64)meta->stringLiteralDataSize
				|| !r2unity_read_string_literal (meta, &lits[i], &bytes, &len)) {
			if (mode != 'j' && mode != '+') {
				r_cons_printf (core->cons, "%zu\t0x%" PFMT64x "\t%u\t<invalid>\n", i, data_off, lits[i].length);
			}
			continue;
		}
		const char *text = len <= INT_MAX? (const char *)bytes: NULL;
		if (mode == '+') {
			char flag[64];
			snprintf (flag, sizeof (flag), "str.unity.%zu", i);
			ut64 addr = base + data_off;
			r_flag_set (core->flags, flag, addr, len);
			if (text) {
				r_meta_set_with_subtype (core->anal, R_META_TYPE_STRING,
					R_STRING_ENC_UTF8, addr, len, text);
			}
		} else if (mode == 'j') {
			pj_o (pj);
			pj_kn (pj, "idx", (ut64)i);
			pj_kn (pj, "data_off", (ut64)data_off);
			pj_kn (pj, "len", (ut64)lits[i].length);
			if (text) {
				pj_ks (pj, "text", text);
			} else {
				pj_knull (pj, "text");
			}
			pj_end (pj);
		} else {
			char *escaped = text? r_str_escape (text): NULL;
			r_cons_printf (core->cons, "%zu\t0x%" PFMT64x "\t%u\t\"%s\"\n", i, data_off, lits[i].length, escaped? escaped: "");
			free (escaped);
		}
		R_FREE (bytes);
	}
	if (mode == 'j') {
		pj_end (pj);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	}
	R_FREE (lits);
	close_metadata (meta, buf);
	return 0;
}

/* ---------- r2unity-P / r2unity-R (interop) ---------- */
static int interop_cmp(const void *a, const void *b) {
	const R2UnityInterop *x = (const R2UnityInterop *)a;
	const R2UnityInterop *y = (const R2UnityInterop *)b;
	const char *xi = x->image_name? x->image_name: "";
	const char *yi = y->image_name? y->image_name: "";
	int c = strcmp (xi, yi);
	if (c) {
		return c;
	}
	const char *xn = x->name? x->name: "";
	const char *yn = y->name? y->name: "";
	return strcmp (xn, yn);
}

static const char *interop_kind_label(uint8_t kind) {
	switch (kind) {
	case R2U_INTEROP_REVERSE_PINVOKE: return "MonoPInvokeCallback";
	case R2U_INTEROP_UNMANAGED_ONLY: return "UnmanagedCallersOnly";
	default: return "reverse";
	}
}

static void pj_interop_wrapper(PJ *pj, const R2UnityInterop *it) {
	if (it->wrapper_va) {
		pj_kn (pj, "wrapper_va", it->wrapper_va);
	}
	if (it->wrapper_index != UINT32_MAX) {
		pj_kn (pj, "wrapper_index", it->wrapper_index);
	}
}

static char *interop_flag_name(const char *prefix, const R2UnityInterop *it) {
	char *name = it->image_name && *it->image_name
		? r_str_newf ("%s.%s.%s", prefix, it->image_name, it->name)
		: r_str_newf ("%s.%s", prefix, it->name);
	if (name) {
		r_name_filter (name, -1);
		if (!r_name_check (name)) {
			R_FREE (name);
		}
	}
	return name;
}

static void print_interop_wrapper_flag(RCore *core, const char *name, ut64 wrapper_va) {
	if (wrapper_va && name) {
		r_cons_printf (core->cons, "'@0x%" PFMT64x "'f %s\n", wrapper_va, name);
		r_cons_printf (core->cons, "'@0x%" PFMT64x "'af+ $$ %s\n", wrapper_va, name);
	}
}

static void apply_interop(RCore *core, const R2UnityInterop *it, bool reverse, ut64 addr) {
	if (!addr || !it->name) {
		return;
	}
	char *name = interop_flag_name (reverse? "sym.unity.reverse": "sym.unity.pinvoke", it);
	if (!name) {
		return;
	}
	if (!reverse) {
		char *indexed = r_str_newf ("%s.%d", name, it->method_index);
		free (name);
		name = indexed;
		if (!name) {
			return;
		}
	}
	r_flag_set (core->flags, name, addr, 1);
	if (reverse) {
		ensure_native_function (core, name, addr, true);
	}
	char *comment = reverse
		? r_str_newf ("ReversePInvoke %s [%s]", it->name, interop_kind_label (it->kind))
		: it->dll_name
			? r_str_newf ("PInvoke %s -> %s!%s", it->name, it->dll_name,
				it->entry_name? it->entry_name: it->name)
			: r_str_newf ("PInvoke %s -> <unresolved>", it->name);
	const char *previous = r_meta_get_string (core->anal, R_META_TYPE_COMMENT, addr);
	if (comment && (!previous || !strstr (previous, comment))) {
		char *combined = previous? r_str_newf ("%s\n%s", previous, comment): strdup (comment);
		if (combined) {
			r_meta_set_string (core->anal, R_META_TYPE_COMMENT, addr, combined);
			free (combined);
		}
	}
	free (comment);
	free (name);
}

static int cmd_interop(RCore *core, bool reverse, char mode) {
	if (mode == '+' && cmd_load_library (core)) {
		return 1;
	}
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	size_t n = 0;
	R2UnityInterop *items = reverse
		? r2unity_enumerate_reverse_pinvokes (meta, &n)
		: r2unity_enumerate_pinvokes (meta, &n);
	R2UnityNativeResult native_result = { 0 };
	size_t method_count = r2unity_metadata_section_count (meta, R2U_SEC_METHODS);
	if (!reverse && mode == '+' && n) {
		find_method_pointers (core, meta, resolve_library_path (core), &native_result);
	}
	if (reverse) {
		const char *lib = resolve_library_path (core);
		if (lib) {
			enrich_reverse_pinvokes_native (core, meta, lib, &items, &n);
		}
	}
	if (items && n > 1) {
		qsort (items, n, sizeof (R2UnityInterop), interop_cmp);
	}

	PJ *pj = NULL;
	if (mode == 'j') {
		pj = pj_new ();
		pj_o (pj);
		pj_kb (pj, "ok", true);
		pj_ki (pj, "version", meta->version);
		pj_ka (pj, reverse? "reverse_pinvokes": "pinvokes");
	} else if (mode == 0 && !reverse) {
		r_cons_printf (core->cons, "# P/Invoke methods (managed -> native), wire version %d\n", meta->version);
		r_cons_printf (core->cons, "# IMAGE\tMETHOD\tDLL\tENTRY\tFLAGS\tCONFIDENCE\n");
	} else if (mode == 0 && reverse) {
		r_cons_printf (core->cons, "# Reverse-P/Invoke methods (native -> managed), wire version %d\n", meta->version);
		r_cons_printf (core->cons, "# IMAGE\tMETHOD\tATTRIBUTE\tFLAGS\tCONFIDENCE\n");
	}

	for (size_t i = 0; i < n; i++) {
		R2UnityInterop *it = &items[i];
		char *attrs = method_attrs_str (it->flags);
		if (mode == 'j') {
			pj_o (pj);
			pj_ks (pj, "image", it->image_name? it->image_name: "");
			pj_ks (pj, "method", it->name? it->name: "");
			pj_kn (pj, "token", (ut64)it->token);
			pj_kn (pj, "flags", (ut64)it->flags);
			pj_kn (pj, "iflags", (ut64)it->iflags);
			pj_kn (pj, "confidence", (ut64)it->confidence);
			pj_interop_wrapper (pj, it);
			if (reverse) {
				pj_ks (pj, "attribute", interop_kind_label (it->kind));
			} else {
				if (it->dll_name) {
					pj_ks (pj, "dll", it->dll_name);
				} else {
					pj_knull (pj, "dll");
				}
				if (it->entry_name) {
					pj_ks (pj, "entry", it->entry_name);
				} else {
					pj_knull (pj, "entry");
				}
			}
			pj_end (pj);
		} else if (mode == '+') {
			ut64 addr = reverse? it->wrapper_va: 0;
			if (!reverse && native_result.method_ptrs && it->method_index >= 0
					&& (size_t)it->method_index < method_count) {
				addr = native_result.method_ptrs[it->method_index];
			}
			apply_interop (core, it, reverse, addr);
		} else if (mode == '*') {
			if (it->name) {
				const char *prefix = reverse? "sym.unity.reverse": "sym.unity";
				char *name = interop_flag_name (prefix, it);
				if (!name) {
					free (attrs);
					continue;
				}
				if (reverse) {
					r_cons_printf (core->cons, "# ReversePInvoke %s [%s]\n", name, interop_kind_label (it->kind));
				} else if (it->dll_name) {
					r_cons_printf (core->cons, "# PInvoke %s -> %s!%s\n", name, it->dll_name, it->entry_name? it->entry_name: it->name);
				} else {
					r_cons_printf (core->cons, "# PInvoke %s -> <unresolved>\n", name);
				}
				if (reverse) {
					print_interop_wrapper_flag (core, name, it->wrapper_va);
				}
				free (name);
			}
		} else {
			if (reverse) {
				r_cons_printf (core->cons, "%s\t%s\t%s\t%s\t%u\n", it->image_name? it->image_name: "", it->name? it->name: "", interop_kind_label (it->kind), *attrs? attrs: "-", (unsigned)it->confidence);
			} else {
				r_cons_printf (core->cons, "%s\t%s\t%s\t%s\t%s\t%u\n",
					it->image_name? it->image_name: "",
					it->name? it->name: "",
					it->dll_name? it->dll_name: "<unresolved>",
					it->entry_name? it->entry_name: "<default>",
					*attrs? attrs: "-",
					(unsigned)it->confidence);
			}
		}
		free (attrs);
	}

	if (mode == 'j') {
		pj_end (pj);
		pj_kn (pj, "count", (ut64)n);
		pj_end (pj);
		r_cons_println (core->cons, pj_string (pj));
		pj_free (pj);
	} else if (mode == 0) {
		r_cons_printf (core->cons, "# summary: %s=%zu\n", reverse? "reverse_pinvokes": "pinvokes", n);
	}
	r2unity_free_interop (items, n);
	r2unity_native_result_fini (&native_result);
	close_metadata (meta, buf);
	return 0;
}

static bool cmd_analyze(RCore *core, unsigned level) {
	MethodOwners origins = { 0 };
	bool ok = !cmd_classes (core, 'A', level == 1? &origins: NULL);
	if (ok && level >= 2) {
		ok = !cmd_symbols (core, 0, &origins) && !cmd_strings (core, '+') &&
			!cmd_interop (core, false, '+') && !cmd_interop (core, true, '+');
	}
	if (ok && level >= 3) {
		ok = !r_core_cmd0 (core, "aar");
	}
	if (ok && level >= 4) {
		ok = !r_core_cmd0 (core, "aaa");
	}
	finish_origins (core, &origins);
	return ok;
}

/* ---------- r2unity-S (SBOM) ---------- */
static int cmd_sbom(RCore *core, char mode) {
	const char *metadata_path = resolve_metadata_path (core);
	const char *exe_path = current_binary_path (core);
	RBuffer *buf = NULL;
	R2UnityMetadata *meta = open_metadata (core, &buf);
	if (!meta) {
		return 1;
	}
	char *out = r2unity_sbom_tostring (meta, exe_path, metadata_path, mode == 'j'? R2U_SBOM_JSON: R2U_SBOM_TEXT);
	if (!out) {
		R_LOG_ERROR ("unable to decode assemblies table for wire version %d", meta->version);
		close_metadata (meta, buf);
		return 1;
	}
	r_cons_printf (core->cons, "%s", out);
	free (out);
	close_metadata (meta, buf);
	return 0;
}

/* ---------- dispatcher ---------- */
static bool r2unity_call(RCorePluginSession *cps, const char *input) {
	if (!input || !r_str_startswith (input, "r2unity")) {
		return false;
	}
	RCore *core = cps->core;
	const char *rest = input + strlen ("r2unity");

	/* "r2unity" alone, or "r2unity?" */
	if (*rest == 0 || *rest == '?') {
		r_cons_cmd_help (core->cons, g_help_msg);
		return true;
	}
	if (*rest != '-') {
		return false;
	}
	rest++;
	/* "r2unity-" followed by the subcommand letter, optionally a modifier
	 *('j' for JSON, '*' for r2 commands, '+' to import), or repeated 'A's. */
	char sub = *rest;
	char mode = 0;
	unsigned level = 1;
	if (sub) {
		rest++;
		while (sub == 'A' && *rest == 'A') {
			level++;
			rest++;
		}
		if (sub != 'A' && (*rest == 'j' || *rest == '*' || *rest == '+')) {
			mode = *rest;
			rest++;
		}
		if (level > 4 || (*rest && *rest != ' ' && *rest != '\t')) {
			r_cons_cmd_help (core->cons, g_help_msg);
			return true;
		}
	}
	while (*rest == ' ' || *rest == '\t') {
		rest++;
	}

	switch (sub) {
	case 'A':
		return cmd_analyze (core, level);
	case 'c':
		return cmd_classes (core, mode, NULL) == 0;
	case 'D':
		return cmd_detect (core, mode == 'j') == 0;
	case 'L':
		return cmd_load_library (core) == 0;
	case 'i':
		return cmd_info (core, mode == 'j') == 0;
	case 's': {
		MethodOwners origins = { 0 };
		bool ok = !cmd_symbols (core, mode, mode? NULL: &origins);
		finish_origins (core, &origins);
		return ok;
	}
	case 'z':
		return cmd_strings (core, mode) == 0;
	case 'P':
		return cmd_interop (core, false, mode) == 0;
	case 'R':
		return cmd_interop (core, true, mode) == 0;
	case 'S':
		return cmd_sbom (core, mode) == 0;
	case '?':
	case 'h':
		r_cons_cmd_help (core->cons, g_help_msg);
		return true;
	default:
		r_cons_cmd_help (core->cons, g_help_msg);
		return true;
	}
}

static bool r2unity_init(RCorePluginSession *cps) {
	RCore *core = cps->core;
	RConfig *cfg = core->config;
	r_config_lock (cfg, false);
	r_config_node_desc (
		r_config_set (cfg, "r2unity.metadata", ""),
			"path to global-metadata.dat (empty = auto-detect)");
	r_config_node_desc (
		r_config_set (cfg, "r2unity.library", ""),
			"path to IL2CPP native library (empty = auto-detect)");
	r_config_node_desc (
		r_config_set (cfg, "r2unity.code_registration", ""),
			"Il2CppCodeRegistration VA override (empty = flags/RBin symbols)");
	r_config_node_desc (
		r_config_set (cfg, "r2unity.metadata_registration", ""),
			"Il2CppMetadataRegistration VA override (empty = flags/RBin symbols)");
	r_config_node_desc (
		r_config_set_b (cfg, "r2unity.force_heuristic", false),
			"force section-scan fallback instead of CodeRegistration parsing");
	r_config_lock (cfg, true);
	return true;
}

static bool r2unity_fini(RCorePluginSession *cps) {
	(void)cps;
	return true;
}

RCorePlugin r_core_plugin_r2unity = {
	.meta = {
		.name = "r2unity",
		.desc = "Unity IL2CPP analyzer (global-metadata.dat)",
		.author = "pancake",
		.license = "MIT",
	},
	.init = r2unity_init,
	.fini = r2unity_fini,
	.call = r2unity_call,
};

#ifndef R2_PLUGIN_INCORE
R_API RLibStruct radare_plugin = {
	.type = R_LIB_TYPE_CORE,
	.data = &r_core_plugin_r2unity,
	.version = R2_VERSION,
	.pkgname = "r2unity"
};
#endif
