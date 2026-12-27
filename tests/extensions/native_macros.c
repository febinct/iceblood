#include <iceblood_extension.h>
#include <string.h>

static int32_t list(ib_call *call) {
    static const char definitions[] =
        "CREATE MACRO \"M_Add\"(\"n\", \"extra\" := 5) AS (\"n\" + \"extra\")\0"
        "CREATE MACRO m_multi() AS ('a;b'), (a BIGINT, b BIGINT) AS (a * b)\0"
        "CREATE MACRO 選択(wanted) AS TABLE (SELECT COLUMNS(list_filter(*, (lambda c: c = wanted))) "
        "FROM (VALUES (41,42)) t(x,y))\0"
        "CREATE MACRO m_read(path) AS TABLE (SELECT v, filename FROM read_json(path, "
        "filename := true, (maximum_object_size = 1000000000)))\0"
        "CREATE MACRO m_add_system(n) AS (\"system\".main.m_add(n))\0"
        "CREATE MACRO m_select_names(src, keep, other := NULL) AS TABLE (SELECT "
        "COLUMNS(list_filter(*, (lambda c: list_contains(keep, c)))) "
        "FROM query_table(CAST(coalesce(other, src) AS VARCHAR)))\0"
        "CREATE MACRO m_quoted(n) AS TABLE (SELECT * FROM query('SELECT 42 AS \"' || "
        "replace(n, '\"', '\"\"') || '\"'))\0"
        "CREATE MACRO m_cycle() AS m_cycle()\0"
        "CREATE MACRO m_add(n) AS TABLE (SELECT m_add(i) AS v FROM range(n) t(i))";
    static const char conflicts[] =
        "CREATE MACRO outer_add() AS TABLE SELECT 8 AS n\0"
        "CREATE MACRO outer_add(n) AS n * 3\0"
        "CREATE MACRO upper() AS TABLE SELECT 2 AS n\0"
        "CREATE MACRO read_blob(x) AS x + 100\0"
        "CREATE MACRO abs(x) AS x + 5";
    static const char malformed[] =
        "CREATE MACRO m_ok() AS 7\0"
        "CREATE OR REPLACE MACRO m_ok() AS 9\0"
        "CREATE MACRO m_ok() AS 10\0"
        "CREATE MACRO Abs(x) AS 0\0"
        "CREATE MACRO \"bad.name\"() AS 1\0"
        "CREATE MACRO m_incomplete() AS 'oops\0"
        "SET VARIABLE bad = 1\0"
        "CREATE MACRO m_other() AS 3; SET VARIABLE bad = 1\0"
        "CREATE MACRO m_last() AS 11";
    static int calls;
    if (++calls != 1 || call->count != 1 || call->argc != 3) goto bad;
    for (uint64_t i = 0; i < 3; ++i) {
        if (call->args[i].type != IB_VARCHAR || !call->args[i].valid[0]) goto bad;
        const ib_string arg = *(const ib_string *)call->args[i].data;
        if (i == 0 ? arg.size != 4 || memcmp(arg.data, "list", 4) : arg.size != 0) goto bad;
    }
    if (call->user && !strcmp(call->user, "conflicts")) {
        *(ib_string *)call->out->data = (ib_string){conflicts, sizeof conflicts - 1};
    } else if (call->user) {
        *(ib_string *)call->out->data = (ib_string){malformed, sizeof malformed - 1};
    } else {
        *(ib_string *)call->out->data = (ib_string){definitions, sizeof definitions - 1};
    }
    call->out->valid[0] = 1;
    return 1;
bad:
    strcpy(call->error, "expected one macro list request");
    return 0;
}

static int32_t add(ib_call *call) {
    for (uint64_t i = 0; i < call->count; ++i) {
        call->out->valid[i] = call->args[0].valid[i];
        if (call->out->valid[i]) {
            uint64_t delta = call->argc == 2 ? ((const uint64_t *)call->args[1].data)[i] : 10;
            ((uint64_t *)call->out->data)[i] = ((const uint64_t *)call->args[0].data)[i] + delta;
        }
    }
    return 1;
}

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    static const uint64_t args[] = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
    static const uint64_t number[] = {IB_BIGINT, IB_BIGINT};
    static ib_function functions[] = {
        {.name = "macro", .kind = IB_HOOK, .argc = 3, .args = args,
         .result = IB_VARCHAR, .scalar = list},
        {.name = "outer_add", .kind = IB_SCALAR, .argc = 1, .args = number,
         .result = IB_BIGINT, .scalar = add},
        {.name = "native_shift", .kind = IB_SCALAR, .argc = 2, .args = number,
         .result = IB_BIGINT, .scalar = add, .flags = IB_QUALIFY_ON_CONFLICT},
        {.name = "native_shift", .kind = IB_SCALAR, .argc = 1, .args = number,
         .result = IB_BIGINT, .scalar = add, .flags = IB_QUALIFY_ON_CONFLICT},
    };
    static ib_extension ext = {
        IB_ABI_V1, sizeof(ib_extension), "native_macros", "1", 1, functions, NULL, NULL,
    };
    (void)error;
    if (abi != IB_ABI_V1) return NULL;
    ext.count = !strcmp(config, "conflicts") ? 4 : 1;
    functions[0].flags = ext.count == 4 ? IB_QUALIFY_ON_CONFLICT : 0;
    functions[0].user = ext.count == 4 ? "conflicts" : !strcmp(config, "malformed") ? "malformed" : NULL;
    return &ext;
}
