#include "mwren.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double cli_clock(void *ud) {
  (void)ud;
  return (double)clock() / (double)CLOCKS_PER_SEC;
}

static void cli_write(MwVM *vm, const char *text, size_t length) {
  (void)vm;
  const char *nul = (const char *)memchr(text, '\0', length);
  size_t n = (nul != NULL) ? (size_t)(nul - text) : length;
  fwrite(text, 1u, n, stdout);
}

static void cli_error(MwVM *vm, MwErrorType type, const char *module, int line,
                      const char *message) {
  (void)vm;
  if (type == MW_ERROR_COMPILE) {
    fprintf(stderr, "[%s line %d] Error: %s\n", module, line, message);
  } else if (type == MW_ERROR_STACK_TRACE) {
    fprintf(stderr, "[%s line %d] in %s\n",
            module != NULL ? module : "main", line, message != NULL ? message : "(script)");
  } else if (type == MW_ERROR_OUT_OF_MEMORY) {
    fprintf(stderr, "Out of memory.\n");
  } else {
    fprintf(stderr, "%s\n", message != NULL ? message : "Runtime error.");
  }
}

static const char *cli_load_module(MwVM *vm, const char *importer, const char *name,
                                   size_t *out_len) {
  (void)vm;
  char path[1024];
  size_t pos = 0u;
  if (name[0] != '/' && importer != NULL) {
    const char *slash = strrchr(importer, '/');
    if (slash != NULL) {
      size_t dlen = (size_t)(slash - importer + 1);
      if (dlen < sizeof(path) - 256u) {
        memcpy(path, importer, dlen);
        pos = dlen;
      }
    }
  }
  const char *n = name;
  if (n[0] == '.' && n[1] == '/') {
    n += 2;
  }
  size_t nlen = strlen(n);
  if (pos + nlen + 6u >= sizeof(path)) {
    return NULL;
  }
  memcpy(path + pos, n, nlen);
  pos += nlen;
  if (nlen < 5u || strcmp(n + nlen - 5u, ".wren") != 0) {
    memcpy(path + pos, ".wren", 5u);
    pos += 5u;
  }
  path[pos] = '\0';

  FILE *f = fopen(path, "rb");
  if (f == NULL) {
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz < 0) { fclose(f); return NULL; }
  char *buf = (char *)malloc((size_t)sz + 1u);
  if (buf == NULL) { fclose(f); return NULL; }
  size_t nr = fread(buf, 1u, (size_t)sz, f);
  buf[nr] = '\0';
  fclose(f);
  if (out_len != NULL) { *out_len = nr; }
  return buf;
}

static void cli_load_module_complete(MwVM *vm, const char *name, const char *src) {
  (void)vm;
  (void)name;
  free((void *)(uintptr_t)src);
}

static void *cli_realloc(void *mem, size_t new_size, void *ud) {
  (void)ud;
  if (new_size == 0u) {
    free(mem);
    return NULL;
  }
  return realloc(mem, new_size);
}

int main(int argc, char **argv) {
  const char *eval_src = NULL;
  const char *file_path = NULL;
  const char *mwb_path = NULL;
  bool show_stats = false;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
      eval_src = argv[++i];
    } else if (strcmp(argv[i], "--mwb") == 0 && i + 1 < argc) {
      mwb_path = argv[++i];
    } else if (strcmp(argv[i], "--stats") == 0) {
      show_stats = true;
    } else if (strcmp(argv[i], "--version") == 0) {
      printf("mwren %s (bits=%d, float64=%d, dispatch=%d, compiler=%d)\n",
             mw_version_string(), MW_VALUE_BITS, MW_OPT_FLOAT64, MW_DISPATCH_MODE, MW_OPT_COMPILER);
      return 0;
    } else {
      file_path = argv[i];
    }
  }

  if (eval_src == NULL && file_path == NULL && mwb_path == NULL) {
    fprintf(stderr, "Usage: mwren-cli [-e \"code\" | --mwb file.mwb | file.wren] [--stats] [--version]\n");
    return 2;
  }

  char *file_buf = NULL;
  size_t src_len = 0u;
  const char *src = eval_src;
  const char *mod = "<eval>";
  const char *open_path = (mwb_path != NULL) ? mwb_path : file_path;

  if (open_path != NULL) {
    FILE *f = fopen(open_path, "rb");
    if (f == NULL) {
      fprintf(stderr, "Could not open file: %s\n", open_path);
      return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
      fclose(f);
      return 1;
    }
    file_buf = (char *)malloc((size_t)sz + 1u);
    if (file_buf == NULL) {
      fclose(f);
      return 1;
    }
    src_len = fread(file_buf, 1u, (size_t)sz, f);
    file_buf[src_len] = '\0';
    fclose(f);
    src = file_buf;
    mod = open_path;
  } else {
    src_len = strlen(src);
  }

  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.realloc_fn = cli_realloc;
  cfg.write_fn = cli_write;
  cfg.error_fn = cli_error;
  cfg.clock_fn = cli_clock;
  cfg.load_module_fn = cli_load_module;
  cfg.load_module_complete_fn = cli_load_module_complete;
  cfg.initial_heap_size = 64u * 1024u * 1024u;

  MwVM *vm = mw_vm_new(&cfg);
  if (vm == NULL) {
    free(file_buf);
    return 1;
  }

  MwResult res = MW_RESULT_OK;
  if (mwb_path != NULL) {
    res = mw_load_bytecode(vm, (const uint8_t *)file_buf, src_len, 0u);
  } else {
#if MW_OPT_COMPILER
    res = mw_interpret(vm, mod, src, src_len);
#else
    (void)mod;
    (void)src;
    (void)src_len;
    fprintf(stderr, "On-target compiler disabled (MW_OPT_COMPILER=0); pass --mwb <file.mwb>.\n");
    res = MW_RESULT_COMPILE_ERROR;
#endif
  }

  if (show_stats) {
    MwVmStats st;
    mw_vm_get_stats(vm, &st);
    fprintf(stderr, "[stats] arena=%uB cap=%uB used=%uB peak=%uB gc=%u reclaimed=%uB\n",
            st.arena_bytes, st.heap_capacity, st.heap_used, st.heap_peak,
            st.gc_count, st.gc_bytes_reclaimed);
  }

  mw_vm_free(vm);
  free(file_buf);

  if (res == MW_RESULT_COMPILE_ERROR) { return 65; }
  if (res != MW_RESULT_OK)            { return 70; }
  return 0;
}
