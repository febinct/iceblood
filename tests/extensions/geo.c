#include <iceblood_extension.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof *(a))
#define T(i) IB_NESTED(i)
enum { PLAIN, EARTH, WEB, GEODETIC, FEATURE, POINTS, CUSTOM, CUSTOM_GEO };

static ib_field plain = {"", IB_BLOB};
static ib_field earth = {"EPSG:4326", IB_BLOB};
static ib_field custom = {"GEOGCRS[\"WGS\",ID[\"OGC\",\"Q1\"]]", IB_BLOB};
static ib_nested_type types[] = {
    [PLAIN] = {IB_GEOMETRY, 1, &plain},
    [EARTH] = {IB_GEOMETRY, 1, &earth},
    [WEB] = {IB_GEOMETRY, 1, (ib_field[]){{"EPSG:3857", IB_BLOB}}},
    [GEODETIC] = {IB_GEOGRAPHY, 1, &earth},
    [FEATURE] = {IB_STRUCT, 2, (ib_field[]){{"g", T(EARTH)}, {"doc", IB_JSON}}},
    [POINTS] = {IB_LIST, 1, (ib_field[]){{NULL, T(GEODETIC)}}},
    [CUSTOM] = {IB_GEOMETRY, 1, &custom},
    [CUSTOM_GEO] = {IB_GEOGRAPHY, 1, &custom},
};

static int32_t echo(ib_call *c) {
    if (c->argc != 1 || !c->out || !c->count) return 0;
    if (c->args->type != c->out->type && c->args->type != IB_BLOB && c->out->type != IB_BLOB) return 0;
    memcpy(c->out->valid, c->args->valid, c->count);
    memcpy(c->out->data, c->args->data, c->count * sizeof(ib_string));
    return 1;
}

/* The schema numbers its Web Mercator result as zero, unlike the module. */
static int change;
static int32_t describe(ib_call *c) {
    static const ib_field columns[] = {{"location", T(0)}, {"info", IB_JSON}};
    const ib_nested_type *type = &types[c->state && change ? EARTH : WEB];
    *(ib_table_schema *)c->out = (ib_table_schema){COUNT(columns), columns, 1, type};
    return 1;
}

static int32_t fetch(ib_call *c) {
    if (c->out[0].type != T(0) || c->out[1].type != IB_JSON) return 0;
    if (*(int *)c->state) {
        c->count = 0;
        return 1;
    }
    *(int *)c->state = 1;
    c->count = 1;
    static const char point[21] = {1, 1};
    *(ib_string *)c->out[0].data = (ib_string){point, sizeof(point)};
    *(ib_string *)c->out[1].data = (ib_string){"{\"n\":2}", 7};
    c->out[0].valid[0] = c->out[1].valid[0] = 1;
    return 1;
}

static int32_t done(ib_call *c) { (void)c; return 1; }

#define COPY(fn, input, output) {.name = fn, .kind = IB_SCALAR, .argc = 1, \
    .args = (const uint64_t[]){input}, .result = output, .scalar = echo, .flags = IB_PARALLEL}
#define ECHO(i) COPY("geo_echo", T(i), T(i))
static ib_function functions[] = {
    ECHO(PLAIN), ECHO(EARTH), ECHO(WEB), ECHO(GEODETIC), ECHO(FEATURE), ECHO(POINTS),
    COPY("geo_echo", IB_JSON, IB_JSON),
    COPY("geo_echo", IB_VARCHAR, IB_VARCHAR),
    COPY("geo_earth", T(EARTH), T(EARTH)),
    COPY("geo_bytes", T(PLAIN), IB_BLOB),
    COPY("geo_value", IB_BLOB, T(PLAIN)),
    COPY("geo_custom", IB_BLOB, T(CUSTOM)),
    COPY("geo_custom_geography", IB_BLOB, T(CUSTOM_GEO)),
    COPY("geo_json", IB_BLOB, IB_JSON),
    COPY("geo_feature", IB_BLOB, T(FEATURE)),
    COPY("geo_pack", T(FEATURE), IB_BLOB),
    {.name = "geo_rows", .kind = IB_TABLE, .flags = IB_DYNAMIC_SCHEMA, .user = &(ib_dynamic_table){0},
     .scalar = describe, .state_size = sizeof(int), .init = describe, .update = fetch, .destroy = done},
};

static ib_extension_with_types module = {
    {IB_ABI_V1, sizeof(module), "geo", "1", COUNT(functions), functions, NULL, NULL},
    COUNT(types), types
};

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    if (abi != IB_ABI_V1 || !config) return NULL;
    if (!*config) return &module.base;
    if (!strcmp(config, "raw")) functions[0].result = IB_GEOMETRY;
    else if (!strcmp(config, "storage")) plain.type = IB_VARCHAR;
    else if (!strcmp(config, "fields")) types[PLAIN].count = 0;
    else if (!strcmp(config, "null-crs")) plain.name = NULL;
    else if (!strcmp(config, "bad-crs")) plain.name = "\xff";
    else if (!strcmp(config, "change")) change = 1;
    else { strcpy(error, "unknown geo config"); return NULL; }
    return &module.base;
}
