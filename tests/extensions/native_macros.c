#include <iceblood_extension.h>
#include <string.h>

static int32_t list(ib_call *call) {
    static const char definitions[] =
        "CREATE MACRO \"M_Add\"(\"n\", \"extra\" := 5) AS (\"n\" + \"extra\")\0"
        "CREATE MACRO m_multi() AS ('a;b'), (a BIGINT, b BIGINT) AS (a * b)\0"
        "CREATE MACRO m_cycle() AS m_cycle()\0"
        "CREATE MACRO m_add(n) AS TABLE (SELECT m_add(i) AS v FROM range(n) t(i))";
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
    if (call->user) {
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

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    static const uint64_t args[] = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
    static ib_function hook = {
        .name = "macro", .kind = IB_HOOK, .argc = 3, .args = args,
        .result = IB_VARCHAR, .scalar = list,
    };
    static const ib_extension ext = {
        IB_ABI_V1, sizeof(ib_extension), "native_macros", "1", 1, &hook, NULL, NULL,
    };
    (void)error;
    if (abi != IB_ABI_V1) return NULL;
    hook.user = !strcmp(config, "malformed") ? &hook : NULL;
    return &ext;
}
