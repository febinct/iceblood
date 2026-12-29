#ifndef IB_DUCK_V1_RUNTIME_H
#define IB_DUCK_V1_RUNTIME_H

#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool runtime_path(const char *path) {
    return path && path[0] == '/' && path[1] != '/' && !strstr(path, "://") && ib_duck_utf8(path, strlen(path));
}

/* python_udf imports CPython with BIND_NOW, before its initializer can
   consult PYUD_PYTHON_LIB. Use that same option. Never probe PATH, spawn
   an interpreter, or initialize or finalize a process-owned interpreter. */
static bool python_runtime(char *error) {
    const char *path = getenv("PYUD_PYTHON_LIB");
    void *current = dlsym(RTLD_DEFAULT, "Py_IsInitialized");
    if ((!path || !*path) && current) return true;
    if (!runtime_path(path)) {
        snprintf(error, IB_ERROR_SIZE, "python_udf requires PYUD_PYTHON_LIB set to the absolute path of a trusted libpython3 shared library");
        return false;
    }

    // Check the public API before promoting the runtime to global scope.
    void *local = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!local) {
        snprintf(error, IB_ERROR_SIZE, "cannot load PYUD_PYTHON_LIB: %s", dlerror());
        return false;
    }
    void *symbol = dlsym(local, "Py_IsInitialized");
    if (!symbol || !dlsym(local, "Py_InitializeEx") || !dlsym(local, "PyType_GetQualName")) {
        snprintf(error, IB_ERROR_SIZE, "PYUD_PYTHON_LIB lacks the CPython API required by python_udf");
        dlclose(local);
        return false;
    }
    if (current) {
        dlclose(local);
        if (current == symbol) return true;
        snprintf(error, IB_ERROR_SIZE, "PYUD_PYTHON_LIB conflicts with the active CPython runtime");
        return false;
    }
    // CPython can retain native callbacks beyond the last connection.
    // Pin the runtime for process lifetime. Subsequent loads reuse it.
    void *global = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!global) snprintf(error, IB_ERROR_SIZE, "cannot expose PYUD_PYTHON_LIB symbols: %s", dlerror());
    dlclose(local);
    return global != NULL;
}

/* Safetensors starts with a little-endian header length and a JSON
   object. Catch truncated downloads and Git LFS pointers without mapping
   the weights. Leave the tensor schema and tokenizer to the extension. */
static bool model_weights(int fd, off_t size) {
    unsigned char prefix[9];
    if (size <= 8 || pread(fd, prefix, sizeof(prefix), 0) != (ssize_t)sizeof(prefix) || prefix[8] != '{') return false;
    uint64_t header = 0;
    for (size_t i = 0; i < 8; ++i) header |= (uint64_t)prefix[i] << (8 * i);
    return header >= 2 && header < (uint64_t)size - 8;
}

/* Without both folder overrides quackformers tries to fetch models at
   initialization. A missing or corrupt file causes a non-unwinding panic.
   Check local inputs first, then let the package decode them in a worker.
   Allow symlinks from a Hugging Face snapshot to its cached blobs. */
static bool model_cache(const char *option, const char *model, char *error) {
    const char *path = getenv(option);
    if (!runtime_path(path)) {
        snprintf(error, IB_ERROR_SIZE, "quackformers requires %s set to an absolute local directory for %s", option, model);
        return false;
    }
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        snprintf(error, IB_ERROR_SIZE, "quackformers cannot open local directory %s for %s", option, model);
        return false;
    }
    const char *files[] = {"tokenizer.json", "model.safetensors"};
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        int fd = openat(dir, files[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        struct stat st;
        bool valid = fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
        bool malformed = valid && !strcmp(files[i], "model.safetensors") && !model_weights(fd, st.st_size);
        if (fd >= 0) close(fd);
        if (malformed) {
            close(dir);
            snprintf(error, IB_ERROR_SIZE, "quackformers invalid safetensors header or missing weights in %s/%s for %s",
                     option, files[i], model);
            return false;
        }
        if (!valid) {
            close(dir);
            snprintf(error, IB_ERROR_SIZE, "quackformers requires a readable nonempty %s/%s for %s", option, files[i], model);
            return false;
        }
    }
    close(dir);
    return true;
}

static bool quackformers_runtime(bool worker, char *error) {
    if (!model_cache("BERT_MODEL_FOLDER", "sentence-transformers/all-MiniLM-L6-v2", error) ||
        !model_cache("JINA_MODEL_FOLDER", "jinaai/jina-embeddings-v2-base-en", error)) return false;
    if (worker) return true;
    snprintf(error, IB_ERROR_SIZE, "quackformers requires worker isolation: use duckcpp.so=capi:/path/to/duckv1.so=/path/to/quackformers.duckdb_extension");
    return false;
}

#endif
