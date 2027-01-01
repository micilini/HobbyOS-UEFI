#include "aml_static.h"
#include "acpi.h"
#include "../libc/memory.h"
#include "../memory/physical_layout.h"

/* Static namespace subset. For S5, prove that the selected preparation
 * paths have no external effects. Never dereference operation regions,
 * search bytes for signatures or guess an unknown operand length. */
#define AML_SCOPE_LIMIT 16u
#define AML_TERM_LIMIT 32768u
#define AML_TOTAL_BYTES (4u * ACPI_TABLE_BYTE_LIMIT)
#define AML_TABLE_LIMIT (ACPI_ROOT_ENTRY_LIMIT + 1u)

typedef struct { const uint8_t *p, *end; } aml_span_t;
typedef struct { char text[AML_STATIC_PATH_BYTES]; unsigned len; } aml_path_t;
typedef struct { aml_span_t terms; aml_path_t scope; bool sleep_only; } aml_frame_t;
typedef struct {
    uint8_t opcode;
    uint64_t number;
    aml_span_t data;
} aml_value_t;

enum {
    AML_DEVICE = 1, AML_HID = 2, AML_UID = 4, AML_ADR = 8, AML_STA = 16,
    AML_CRS = 32, AML_DEP = 64
};

typedef struct {
    aml_static_device_t device;
    unsigned fields, search;
} aml_node_t;

typedef struct {
    aml_node_t nodes[AML_STATIC_DEVICE_LIMIT];
    unsigned count;
    aml_static_status_t sleep;
    uint8_t type_a, type_b;
} aml_catalog_t;

enum { AML_NEW, AML_BUILDING, AML_PUBLISHED };
static unsigned aml_state, aml_tables, aml_terms, aml_bytes;
static aml_static_status_t aml_failure;
/* Parse each complete table into a separate candidate. The iterative scope
 * stack and both catalogs are boot storage, never kernel stack allocations. */
static aml_frame_t aml_frames[AML_SCOPE_LIMIT + 1];
static aml_catalog_t aml_catalogs[2];
static unsigned aml_current;

static size_t remaining(aml_span_t span)
{
    return (size_t)(span.end - span.p);
}

static uint64_t little(const uint8_t *p, unsigned n)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < n; ++i)
        value |= (uint64_t)p[i] << (8 * i);
    return value;
}

/* A field width uses the same encoding as a package length. */
static bool encoded_length(aml_span_t *stream, uint32_t *length)
{
    if (!remaining(*stream)) return false;
    const uint8_t *p = stream->p;
    unsigned extra = p[0] >> 6;
    if (remaining(*stream) <= extra || (extra && (p[0] & 0x30))) return false;
    *length = extra ? (p[0] & 15) | (little(p + 1, extra) << 4) : p[0];
    stream->p += 1 + extra;
    return true;
}

/* PkgLength includes its own encoding, but never the opcode. */
static bool package(aml_span_t *stream, aml_span_t *body)
{
    aml_span_t content = *stream;
    uint32_t length;
    if (!encoded_length(&content, &length) || length > remaining(*stream) ||
        length < (size_t)(content.p - stream->p)) return false;
    stream->p += length;
    *body = (aml_span_t){content.p, stream->p};
    return true;
}

static bool parent(aml_path_t *path)
{
    if (path->len <= 1) return false;
    path->len -= path->len == 5 ? 4 : 5;
    path->text[path->len] = 0;
    return true;
}

static bool name_char(uint8_t c, unsigned pos)
{
    return c == '_' || (c >= 'A' && c <= 'Z') || (pos && c >= '0' && c <= '9');
}

static aml_static_status_t name(aml_span_t *s, const aml_path_t *scope, aml_path_t *out,
                                bool allow_null)
{
    *out = *scope;
    if (remaining(*s) && *s->p == '\\') {
        ++s->p;
        *out = (aml_path_t){"\\", 1};
    } else {
        while (remaining(*s) && *s->p == '^') {
            ++s->p;
            if (!parent(out)) return AML_STATIC_INVALID;
        }
    }
    if (!remaining(*s)) return AML_STATIC_INVALID;
    unsigned count = 1;
    if (*s->p == 0) {
        ++s->p;
        return allow_null ? AML_STATIC_OK : AML_STATIC_INVALID;
    }
    if (*s->p == 0x2e) {
        ++s->p;
        count = 2;
    } else if (*s->p == 0x2f) {
        if (remaining(*s) < 2 || !s->p[1]) return AML_STATIC_INVALID;
        count = s->p[1];
        s->p += 2;
    }
    if (remaining(*s) < count * 4) return AML_STATIC_INVALID;
    for (unsigned i = 0; i < count; ++i) {
        if (out->len + 5 >= sizeof(out->text)) return AML_STATIC_NO_SPACE;
        if (out->len > 1) out->text[out->len++] = '.';
        for (unsigned j = 0; j < 4; ++j) {
            if (!name_char(*s->p, j)) return AML_STATIC_INVALID;
            out->text[out->len++] = *s->p++;
        }
    }
    out->text[out->len] = 0;
    return AML_STATIC_OK;
}

static bool is_integer(uint8_t op)
{
    return op == 0 || op == 1 || op == 0xff || op == 0x0a || op == 0x0b ||
           op == 0x0c || op == 0x0e;
}

static aml_static_status_t value(aml_span_t *s, aml_value_t *v)
{
    if (!remaining(*s)) return AML_STATIC_INVALID;
    v->opcode = *s->p++;
    unsigned op = v->opcode;
    if (op == 0 || op == 1 || op == 0xff) {
        v->number = op == 0xff ? UINT64_MAX : op;
    } else if (is_integer(op)) {
        unsigned bytes = op == 0x0e ? 8 : 1u << (op - 0x0a);
        if (bytes > remaining(*s)) return AML_STATIC_INVALID;
        v->number = little(s->p, bytes);
        s->p += bytes;
    } else if (op == 0x0d) {
        v->data.p = s->p;
        while (remaining(*s) && *s->p) ++s->p;
        if (!remaining(*s)) return AML_STATIC_INVALID;
        v->data.end = s->p++;
    } else if (op == 0x11 || op == 0x12 || op == 0x13) {
        if (!package(s, &v->data)) return AML_STATIC_INVALID;
    } else return AML_STATIC_UNSUPPORTED;
    return AML_STATIC_OK;
}

static aml_static_status_t number(aml_span_t *s, uint64_t *n)
{
    aml_value_t v;
    aml_static_status_t status = value(s, &v);
    if (status != AML_STATIC_OK) return status;
    if (!is_integer(v.opcode)) return AML_STATIC_UNSUPPORTED;
    *n = v.number;
    return AML_STATIC_OK;
}

static aml_static_status_t identity(const aml_value_t *v, bool hid, char *id)
{
    if (v->opcode == 0x0d) {
        size_t len = remaining(v->data);
        if (!len) return AML_STATIC_INVALID;
        if (len >= AML_STATIC_ID_BYTES) return AML_STATIC_NO_SPACE;
        for (size_t i = 0; i < len; ++i)
            if (v->data.p[i] < 0x20 || v->data.p[i] > 0x7e) return AML_STATIC_INVALID;
        memcpy(id, v->data.p, len);
        id[len] = 0;
    } else if (!is_integer(v->opcode)) return AML_STATIC_UNSUPPORTED;
    else if (hid) {
        /* The packed EISA identifier uses network byte order. */
        if (v->number > UINT32_MAX) return AML_STATIC_INVALID;
        uint32_t code = __builtin_bswap32((uint32_t)v->number);
        if (code >> 31) return AML_STATIC_INVALID;
        for (unsigned i = 0; i < 3; ++i) {
            unsigned c = (code >> (26 - i * 5)) & 31;
            if (!c || c > 26) return AML_STATIC_INVALID;
            id[i] = 'A' + c - 1;
        }
        for (unsigned i = 0; i < 4; ++i)
            id[3 + i] = "0123456789ABCDEF"[(code >> (12 - i * 4)) & 15];
        id[7] = 0;
    } else {
        uint64_t n = v->number;
        unsigned digits = 1;
        for (uint64_t q = n; q >= 10; q /= 10) ++digits;
        id[digits] = 0;
        while (digits) {
            id[--digits] = '0' + n % 10;
            n /= 10;
        }
    }
    return AML_STATIC_OK;
}

static aml_static_status_t resource(aml_static_device_t *dev, aml_static_kind_t kind,
                                    uint64_t first, uint64_t bytes)
{
    uint64_t limit = kind == AML_STATIC_MMIO ? PHYSICAL_ADDRESS_LIMIT :
                     kind == AML_STATIC_IO ? 65536 :
                     kind == AML_STATIC_ISA_IRQ ? 16 : UINT64_C(1) << 32;
    if (!bytes || first >= limit || bytes > limit - first) return AML_STATIC_INVALID;
    if (dev->resource_count == AML_STATIC_RESOURCE_LIMIT) return AML_STATIC_NO_SPACE;
    for (unsigned i = 0; i < dev->resource_count; ++i) {
        const aml_static_resource_t *r = &dev->resources[i];
        if (r->kind == kind && r->first < first + bytes && first < r->first + r->bytes)
            return AML_STATIC_CONFLICT;
    }
    dev->resources[dev->resource_count++] = (aml_static_resource_t){kind, first, bytes};
    return AML_STATIC_OK;
}

static aml_static_status_t descriptor(aml_static_device_t *dev, uint8_t tag,
                                      const uint8_t *data, unsigned length)
{
    switch (tag) {
    case 0x22: case 0x23: { /* IRQ */
        unsigned mask = little(data, 2);
        if (!mask || (tag == 0x23 && (data[2] & 0xc6))) return AML_STATIC_INVALID;
        if (mask & (mask - 1)) return AML_STATIC_UNSUPPORTED;
        return resource(dev, AML_STATIC_ISA_IRQ, __builtin_ctz(mask), 1);
    }
    case 0x47: /* IO, fixed 16-bit decode */
        if (data[0] != 1 || little(data + 1, 2) != little(data + 3, 2))
            return AML_STATIC_UNSUPPORTED;
        return resource(dev, AML_STATIC_IO, little(data + 1, 2), data[6]);
    case 0x4b: /* FixedIO */
        return resource(dev, AML_STATIC_IO, little(data, 2), data[2]);
    case 0x86: { /* Memory32Fixed */
        if (length != 9 || data[0] > 1) return AML_STATIC_INVALID;
        uint64_t first = little(data + 1, 4), bytes = little(data + 5, 4);
        if (first + bytes > (UINT64_C(1) << 32)) return AML_STATIC_INVALID;
        return resource(dev, AML_STATIC_MMIO, first, bytes);
    }
    case 0x89: /* Extended IRQ, consumer without a resource source */
        if (length < 6 || (data[0] & 0xe0) || !data[1] || length < 2 + 4u * data[1])
            return AML_STATIC_INVALID;
        if (!(data[0] & 1) || length != 6 || data[1] != 1) return AML_STATIC_UNSUPPORTED;
        return resource(dev, AML_STATIC_IRQ, little(data + 2, 4), 1);
    case 0x88: case 0x87: case 0x8a: { /* Word, DWord or QWord address space */
        unsigned width = tag == 0x88 ? 2 : tag == 0x87 ? 4 : 8;
        if (length < 3 + 5 * width) return AML_STATIC_INVALID;
        if (length != 3 + 5 * width || data[0] > 1 || data[1] != 0x0d ||
            little(data + 3, width) || little(data + 3 + 3 * width, width))
            return AML_STATIC_UNSUPPORTED;
        uint64_t low = little(data + 3 + width, width);
        uint64_t high = little(data + 3 + 2 * width, width);
        uint64_t bytes = little(data + 3 + 4 * width, width);
        if (high < low || !bytes || high - low != bytes - 1) return AML_STATIC_INVALID;
        return resource(dev, data[0] ? AML_STATIC_IO : AML_STATIC_MMIO, low, bytes);
    }
    default: return AML_STATIC_UNSUPPORTED;
    }
}

static aml_static_status_t resources(aml_static_device_t *dev, aml_span_t s)
{
    uint64_t bytes;
    aml_static_status_t status = number(&s, &bytes);
    if (status != AML_STATIC_OK) return status;
    if (bytes != remaining(s)) return AML_STATIC_INVALID;
    const uint8_t *start = s.p;
    while (remaining(s)) {
        uint8_t tag = *s.p++;
        unsigned length = tag & 7;
        if (tag & 0x80) {
            if (remaining(s) < 2) return AML_STATIC_INVALID;
            length = little(s.p, 2);
            s.p += 2;
        }
        if (length > remaining(s)) return AML_STATIC_INVALID;
        if (tag == 0x79) {
            if (remaining(s) != 1) return AML_STATIC_INVALID;
            if (*s.p) {
                uint8_t sum = 0;
                for (const uint8_t *p = start; p < s.end; ++p) sum += *p;
                if (sum) return AML_STATIC_INVALID;
            }
            return AML_STATIC_OK;
        }
        status = descriptor(dev, tag, s.p, length);
        if (status != AML_STATIC_OK) return status;
        s.p += length;
    }
    return AML_STATIC_INVALID;
}

static aml_static_status_t dependencies(aml_node_t *node, const aml_path_t *scope, aml_span_t s)
{
    if (!remaining(s)) return AML_STATIC_INVALID;
    unsigned count = *s.p++;
    if (count > AML_STATIC_DEPENDENCY_LIMIT) return AML_STATIC_NO_SPACE;
    for (unsigned i = 0; i < count; ++i) {
        aml_path_t path;
        if (remaining(s) && name_char(*s.p, 0)) node->search |= 1u << i;
        aml_static_status_t status = name(&s, scope, &path, false);
        if (status != AML_STATIC_OK) return status;
        memcpy(node->device.dependencies[i], path.text, path.len + 1);
    }
    if (remaining(s)) return AML_STATIC_INVALID;
    node->device.dependency_count = count;
    return AML_STATIC_OK;
}

/* Collect only root objects. All power results are discarded on any table
 * failure, so this side index needs no copy of the device rollback catalog.
 * Reserve space for each required name independently of optional helpers.
 * A helper that does not fit is unavailable, never mistaken for a literal.
 * No borrowed AML pointer survives a feed. */
enum {
    POWER_S5, POWER_TTS, POWER_PTS, POWER_ROOTS,
    POWER_HELPERS = 256, POWER_FIELDS = 4096, POWER_BYTES = 4096, POWER_ARENA = 16384,
    POWER_DEPTH = 8, POWER_CALLS = 4, POWER_STEPS = 256, POWER_OPERANDS = 1024,
    POWER_INTEGER = 1, POWER_PACKAGE = 4, POWER_METHOD = 8, POWER_OPAQUE = 255
};

typedef struct {
    uint32_t tag;
    uint16_t offset, size;
    uint8_t type, expected, arguments;
    bool external, conflict, nested, lexical_root, region_operand;
} power_symbol_t;

static struct {
    power_symbol_t names[POWER_ROOTS + POWER_HELPERS];
    uint32_t fields[POWER_FIELDS];
    uint8_t data[POWER_ROOTS * POWER_BYTES + POWER_ARENA];
    unsigned count, field_count, used;
    bool unknown_fields;
} power;

_Static_assert(sizeof(power.data) <= UINT16_MAX, "Power symbol offsets must fit");
_Static_assert(sizeof(power) <= 50u * 1024u, "Static power index budget");

static void power_begin(void)
{
    static const char tags[POWER_ROOTS][5] = {"_S5_", "_TTS", "_PTS"};
    for (unsigned i = 0; i < POWER_ROOTS; ++i)
        power.names[i].tag = little((const uint8_t *)tags[i], 4);
    power.count = POWER_ROOTS;
    power.used = POWER_ROOTS * POWER_BYTES;
}

static power_symbol_t *power_find(uint32_t tag)
{
    for (unsigned i = 0; i < power.count; ++i)
        if (power.names[i].tag == tag) return &power.names[i];
    return NULL;
}

static power_symbol_t *power_slot(const aml_path_t *path)
{
    uint32_t tag = little((const uint8_t *)path->text + 1, 4);
    power_symbol_t *sym = power_find(tag);
    if (!sym) {
        if (power.count == POWER_ROOTS + POWER_HELPERS) return NULL;
        sym = &power.names[power.count++];
        sym->tag = tag;
        for (unsigned i = 0; i < power.field_count; ++i)
            if (power.fields[i] == tag) sym->type = POWER_OPAQUE;
    }
    if (path->len != 5) {
        sym->nested = true;
        return NULL;
    }
    return sym;
}

/* Thousands of root fields can precede the first sleep package. Keep
 * their names for conflict detection without consuming helper slots. */
static void power_field(const aml_path_t *path)
{
    uint32_t tag = little((const uint8_t *)path->text + 1, 4);
    power_symbol_t *sym = power_find(tag);
    if (sym) {
        if (sym->type) sym->conflict = true;
        sym->type = POWER_OPAQUE;
    } else if (power.field_count < POWER_FIELDS) {
        power.fields[power.field_count++] = tag;
    } else {
        power.unknown_fields = true;
    }
}

static void power_declare(const aml_path_t *path, bool lexical_root, unsigned type,
                          aml_span_t data)
{
    power_symbol_t *sym = power_slot(path);
    if (!sym) return;
    if (sym->type) {
        sym->conflict = true;
        return;
    }
    sym->type = POWER_OPAQUE;
    if (type == POWER_OPAQUE || !remaining(data) || remaining(data) > POWER_BYTES) return;
    unsigned index = sym - power.names;
    if (index < POWER_ROOTS) sym->offset = index * POWER_BYTES;
    else {
        if (remaining(data) > sizeof(power.data) - power.used) return;
        sym->offset = power.used;
        power.used += remaining(data);
    }
    sym->type = type;
    sym->size = remaining(data);
    sym->lexical_root = lexical_root;
    memcpy(power.data + sym->offset, data.p, sym->size);
}

static void power_opaque(const aml_path_t *path)
{
    power_declare(path, false, POWER_OPAQUE, (aml_span_t){0});
}

static void power_external(const aml_path_t *path, uint8_t type, uint8_t args)
{
    power_symbol_t *sym = power_slot(path);
    if (!sym) return;
    if (sym->external && (sym->expected != type || sym->arguments != args))
        sym->conflict = true;
    sym->external = true;
    sym->expected = type;
    sym->arguments = args;
}

static aml_span_t power_body(const power_symbol_t *sym)
{
    const uint8_t *p = power.data + sym->offset;
    return (aml_span_t){p, p + sym->size};
}

static aml_static_status_t power_check(const power_symbol_t *sym)
{
    if (!sym) return AML_STATIC_UNSUPPORTED;
    if (sym->conflict) return AML_STATIC_CONFLICT;
    if (!sym->type) return sym->external ? AML_STATIC_UNSUPPORTED : AML_STATIC_ABSENT;
    if (sym->type == POWER_OPAQUE) return AML_STATIC_UNSUPPORTED;
    if (sym->external) {
        unsigned args = sym->type == POWER_METHOD ? *power_body(sym).p & 7u : 0;
        if (sym->expected != sym->type || sym->arguments != args) return AML_STATIC_UNSUPPORTED;
    }
    return AML_STATIC_OK;
}

/* In a root method an unqualified single segment can only resolve at the
 * root if there is no child namespace shadowing it. Never drop a prefix or
 * fall back from a relative multi-segment path to a matching leaf name. */
static bool power_reference(aml_span_t *s, bool bare, const power_symbol_t **out)
{
    if (remaining(*s) && *s->p == '\\') ++s->p;
    else if (!bare) return false;
    if (remaining(*s) < 4) return false;
    for (unsigned i = 0; i < 4; ++i)
        if (!name_char(s->p[i], i)) return false;
    *out = power_find(little(s->p, 4));
    s->p += 4;
    return *out != NULL;
}

static aml_static_status_t power_number(aml_span_t *s, bool bare, bool region, uint64_t *n)
{
    if (!remaining(*s) || is_integer(*s->p)) return number(s, n);
    /* The side index may contain results from an earlier failed candidate.
     * Never use these to admit a later device table. */
    if (region && aml_failure != AML_STATIC_OK) return AML_STATIC_UNSUPPORTED;
    const power_symbol_t *sym;
    if (!power_reference(s, bare, &sym)) return AML_STATIC_UNSUPPORTED;
    aml_static_status_t status = power_check(sym);
    if (status == AML_STATIC_CONFLICT) return status;
    if (status != AML_STATIC_OK || sym->type != POWER_INTEGER) return AML_STATIC_UNSUPPORTED;
    aml_span_t data = power_body(sym);
    if (number(&data, n) != AML_STATIC_OK || remaining(data)) return AML_STATIC_UNSUPPORTED;
    if (region) power.names[sym - power.names].region_operand = true;
    return AML_STATIC_OK;
}

/* ACPI 7.4.2 encodes both PM1 values in a single integer. The split
 * two-element and padded four-element forms are also common. Never mask
 * off a bad sleep type, nonzero reserved field, or oversized integer. */
static aml_static_status_t sleep_types(aml_catalog_t *catalog, aml_span_t data, bool bare)
{
    aml_value_t v;
    aml_static_status_t status = value(&data, &v);
    if (status != AML_STATIC_OK) return status;
    if (remaining(data) || (v.opcode != 0x12 && v.opcode != 0x13)) return AML_STATIC_UNSUPPORTED;
    aml_span_t s = v.data;
    if (!remaining(s)) return AML_STATIC_INVALID;
    uint64_t count, types[4] = {0};
    if (v.opcode == 0x12) count = *s.p++;
    else {
        status = power_number(&s, bare, false, &count);
        if (status != AML_STATIC_OK) return status;
    }
    if (count != 1 && count != 2 && count != 4) return AML_STATIC_INVALID;
    for (unsigned i = 0; i < count; ++i) {
        status = power_number(&s, bare, false, &types[i]);
        if (status != AML_STATIC_OK) return status;
    }
    if (count == 1) {
        types[1] = types[0] >> 8;
        types[0] &= 255u;
    }
    if (remaining(s) || types[0] > 7 || types[1] > 7 || types[2] || types[3])
        return AML_STATIC_INVALID;
    catalog->type_a = types[0];
    catalog->type_b = types[1];
    return AML_STATIC_OK;
}

/* Only private locals can be written. Without the DSDT integer width, keep
 * the same result at 32 and 64 bits. Logical true is all ones in either
 * width and can only be consumed as a truth value. */
typedef struct {
    const power_symbol_t *method;
    aml_span_t branch[POWER_DEPTH + 1];
    unsigned depth, assigned, argc;
    uint64_t local[8], arg[7];
} power_call_t;

static bool store_local(power_call_t *call, aml_span_t *s, uint64_t n)
{
    if (!remaining(*s)) return false;
    unsigned target = *s->p++;
    if (target < 0x60 || target > 0x67) return false;
    unsigned i = target - 0x60;
    call->local[i] = n;
    call->assigned |= 1u << i;
    return true;
}

/* Increment and Decrement are statements only. Never resolve a reference
 * or mutate an argument, a namespace object or an operand of a predicate. */
static bool adjust_local(power_call_t *call, aml_span_t *s, bool increment)
{
    if (!remaining(*s)) return false;
    unsigned i = *s->p++ - 0x60u;
    if (i >= 8 || !(call->assigned & (1u << i))) return false;
    uint64_t n = call->local[i];
    if (n > UINT32_MAX || (increment ? n == UINT32_MAX : !n)) return false;
    call->local[i] = increment ? n + 1 : n - 1;
    return true;
}

static bool power_bare(const power_symbol_t *sym)
{
    return sym->lexical_root && !sym->nested;
}

static bool scalar(power_call_t *call, aml_span_t *s, uint64_t *n)
{
    if (!remaining(*s)) return false;
    unsigned op = *s->p;
    if (op >= 0x68 && op <= 0x6e) {
        if (op - 0x68 >= call->argc) return false;
        ++s->p;
        *n = call->arg[op - 0x68];
        return true;
    }
    if (op >= 0x60 && op <= 0x67) {
        ++s->p;
        *n = call->local[op - 0x60];
        return (call->assigned & (1u << (op - 0x60))) != 0;
    }
    /* A Name initializer is not a constant at method invocation. For
     * example, \_SB._INI can change it before _PTS. Exclude namespace
     * values here, including those passed through locals or helper args. */
    return is_integer(op) && op != 0x0e && number(s, n) == AML_STATIC_OK && *n <= UINT32_MAX;
}

static bool start_method(power_call_t *call, const power_symbol_t *sym, unsigned argc)
{
    if (power_check(sym) != AML_STATIC_OK || sym->type != POWER_METHOD) return false;
    aml_span_t body = power_body(sym);
    unsigned flags = *body.p++;
    if (argc > 7 || (flags != argc && flags != (8u | argc))) return false; /* SyncLevel zero. */
    *call = (power_call_t){.method = sym, .branch = {body}, .argc = argc};
    return true;
}

typedef struct {
    power_call_t calls[POWER_CALLS];
    unsigned count, steps, operands;
} power_run_t;

static bool start_helper(power_run_t *run, aml_span_t *s, power_call_t *next)
{
    const power_symbol_t *helper;
    bool bare = power_bare(run->calls[run->count - 1].method);
    if (run->count == POWER_CALLS || !power_reference(s, bare, &helper) ||
        power_check(helper) != AML_STATIC_OK || helper->type != POWER_METHOD)
        return false;
    for (unsigned i = 0; i < run->count; ++i)
        if (run->calls[i].method == helper) return false;
    return start_method(next, helper, *power_body(helper).p & 7u);
}

static bool expression(power_run_t *run, aml_span_t *s, uint64_t *out)
{
    power_call_t leaf, *caller = &run->calls[run->count - 1], *call = caller;
    aml_span_t *resume = NULL;
    struct operation { unsigned op; bool second; uint64_t a; } pending[POWER_DEPTH];
    unsigned depth = 0;
    for (;;) {
        if (!remaining(*s) || ++run->operands > POWER_OPERANDS) return false;
        unsigned op = *s->p;
        if ((op >= 0x90 && op <= 0x95) || op == 0x72 || op == 0x74 ||
            op == 0x77 || op == 0x79 || op == 0x7a || op == 0x7b ||
            op == 0x7d || op == 0x7f || op == 0x85) {
            if (depth == POWER_DEPTH) return false;
            ++s->p;
            pending[depth++] = (struct operation){.op = op};
            continue;
        }
        if (op == '\\' || name_char(op, 0)) {
            /* An expression may call a proven leaf whose entire body is
             * Return(integer expression). Suspend the caller once. Neither
             * the arguments nor that return may call another method. */
            if (resume || depth == POWER_DEPTH || !start_helper(run, s, &leaf) ||
                !remaining(leaf.branch[0]) || *leaf.branch[0].p++ != 0xa4 ||
                ++run->steps > POWER_STEPS) return false;
            resume = s;
            pending[depth++] = (struct operation){.op = 0x14};
            if (!leaf.argc) {
                call = &leaf;
                s = &leaf.branch[0];
            }
            continue;
        }
        uint64_t n;
        if (!scalar(call, s, &n)) return false;
        for (;;) {
            if (!depth) {
                *out = n;
                return true;
            }
            struct operation *p = &pending[depth - 1];
            if (p->op == 0x14) {
                if (call == caller) {
                    /* Each actual is evaluated in the caller before
                     * switching both scope and input to the return. */
                    if (p->a >= leaf.argc) return false;
                    leaf.arg[p->a++] = n;
                    if (p->a == leaf.argc) {
                        call = &leaf;
                        s = &leaf.branch[0];
                    }
                    break;
                }
                if (remaining(*s)) return false;
                --depth;
                s = resume;
                resume = NULL;
                call = caller;
                continue;
            }
            if (p->op != 0x92 && !p->second) {
                p->a = n;
                p->second = true;
                break;
            }
            --depth;
            uint64_t a = p->a;
            if ((a > UINT32_MAX || n > UINT32_MAX) && (p->op < 0x90 || p->op > 0x92))
                return false;
            switch (p->op) {
            case 0x90: n = a && n; break;
            case 0x91: n = a || n; break;
            case 0x92: n = !n; break;
            case 0x93: n = a == n; break;
            case 0x94: n = a > n; break;
            case 0x95: n = a < n; break;
            case 0x72: n = a + n; break;
            case 0x74:
                if (a < n) return false;
                n = a - n;
                break;
            /* Both inputs fit 32 bits. The exact product and a shift by
             * at most 31 fit 64 bits. Reject wide results below. */
            case 0x77: n = a * n; break;
            case 0x79:
            case 0x7a:
                if (n >= 32) return false;
                n = p->op == 0x79 ? a << n : a >> n;
                break;
            case 0x7b: n = a & n; break;
            case 0x7d: n = a | n; break;
            case 0x7f: n = a ^ n; break;
            case 0x85:
                if (!n) return false;
                n = a % n;
                break;
            default: return false;
            }
            if (p->op >= 0x90) n = n ? UINT64_MAX : 0;
            /* Arithmetic is an expression only. Require NullName, so no
             * operand can mutate the other operand during evaluation. */
            else if (n > UINT32_MAX || !remaining(*s) || *s->p++ != 0) return false;
        }
    }
}

/* Only the root hooks receive state 5. Helpers have their own integer
 * arguments and fresh locals. All calls share the statement budget.
 * Both method and expression stacks are iterative. No firmware execution. */
static aml_static_status_t sleep_method(aml_catalog_t *catalog, const power_symbol_t *sym,
                                        bool want_package)
{
    power_run_t run = {.count = 1};
    if (!start_method(run.calls, sym, !want_package)) return AML_STATIC_UNSUPPORTED;
    if (!want_package) run.calls[0].arg[0] = 5;
    while (run.count) {
        power_call_t *call = &run.calls[run.count - 1];
        aml_span_t *s = &call->branch[call->depth];
        if (!remaining(*s)) {
            if (call->depth) --call->depth;
            else --run.count;
            continue;
        }
        if (++run.steps > POWER_STEPS) return AML_STATIC_UNSUPPORTED;
        unsigned op = *s->p++;
        uint64_t n = 0;
        if (op == 0xa3) continue;
        if (op == 0xa4) { /* Return */
            if (run.count == 1 && want_package) {
                bool bare = power_bare(sym);
                if (remaining(*s) && (*s->p == 0x12 || *s->p == 0x13))
                    return sleep_types(catalog, *s, bare);
                const power_symbol_t *object;
                if (!power_reference(s, bare, &object) || remaining(*s))
                    return AML_STATIC_UNSUPPORTED;
                if (object->conflict) return AML_STATIC_CONFLICT;
                if (power_check(object) != AML_STATIC_OK || object->type != POWER_PACKAGE)
                    return AML_STATIC_UNSUPPORTED;
                return sleep_types(catalog, power_body(object), power_bare(object));
            }
            if (!expression(&run, s, &n) || remaining(*s)) return AML_STATIC_UNSUPPORTED;
            --run.count;
        } else if (op == 0x70) { /* Store */
            if (!expression(&run, s, &n) || !store_local(call, s, n))
                return AML_STATIC_UNSUPPORTED;
        } else if (op == 0x75 || op == 0x76) {
            if (++run.operands > POWER_OPERANDS || !adjust_local(call, s, op == 0x75))
                return AML_STATIC_UNSUPPORTED;
        } else if (op == 0xa0 || op == 0xa2) { /* If or While */
            const uint8_t *statement = s->p - 1;
            aml_span_t yes, no;
            if (call->depth == POWER_DEPTH || !package(s, &yes) ||
                !expression(&run, &yes, &n))
                return AML_STATIC_UNSUPPORTED;
            if (op == 0xa2) {
                /* Resume at While after the body. Even an empty iteration
                 * must pay for the statement and its entire predicate. */
                if (n) {
                    s->p = statement;
                    call->branch[++call->depth] = yes;
                }
                continue;
            }
            bool alternative = remaining(*s) && *s->p == 0xa1;
            if (alternative) {
                ++s->p;
                if (!package(s, &no)) return AML_STATIC_UNSUPPORTED;
            }
            if (n) call->branch[++call->depth] = yes;
            else if (alternative) call->branch[++call->depth] = no;
        } else {
            --s->p;
            if (run.count == POWER_CALLS) return AML_STATIC_UNSUPPORTED;
            power_call_t *next = &run.calls[run.count];
            if (!start_helper(&run, s, next)) return AML_STATIC_UNSUPPORTED;
            /* Read every argument in the caller's scope. No partially
             * initialized callee may affect a later argument. */
            for (unsigned i = 0; i < next->argc; ++i)
                if (!expression(&run, s, &next->arg[i]))
                    return AML_STATIC_UNSUPPORTED;
            ++run.count;
        }
    }
    return want_package ? AML_STATIC_UNSUPPORTED : AML_STATIC_OK;
}

static aml_static_status_t power_finish(aml_catalog_t *catalog)
{
    for (unsigned i = 0; i < power.count; ++i) {
        const power_symbol_t *sym = &power.names[i];
        if (i < POWER_ROOTS && sym->conflict) return AML_STATIC_CONFLICT;
        if (sym->region_operand && power_check(sym) != AML_STATIC_OK) return power_check(sym);
    }
    if (power.unknown_fields) return AML_STATIC_UNSUPPORTED;
    for (unsigned i = POWER_TTS; i <= POWER_PTS; ++i) {
        const power_symbol_t *sym = &power.names[i];
        if (power_check(sym) == AML_STATIC_ABSENT) continue;
        aml_static_status_t status = sleep_method(catalog, sym, false);
        if (status != AML_STATIC_OK) return status;
    }
    const power_symbol_t *s5 = &power.names[POWER_S5];
    aml_static_status_t status = power_check(s5);
    if (status != AML_STATIC_OK) return status;
    if (s5->type == POWER_METHOD) return sleep_method(catalog, s5, true);
    if (s5->type != POWER_PACKAGE) return AML_STATIC_UNSUPPORTED;
    return sleep_types(catalog, power_body(s5), power_bare(s5));
}

/* Only a root field can introduce a root NameSeg. Recognize the names
 * without touching the region. Other field encodings veto static S5. */
static aml_static_status_t root_fields(const aml_path_t *scope, unsigned op, aml_span_t body)
{
    aml_path_t path;
    if (name(&body, scope, &path, false) != AML_STATIC_OK) return AML_STATIC_UNSUPPORTED;
    if (op != 0x5b81 && name(&body, scope, &path, false) != AML_STATIC_OK)
        return AML_STATIC_UNSUPPORTED;
    uint64_t bank;
    if (op == 0x5b87 && number(&body, &bank) != AML_STATIC_OK) return AML_STATIC_UNSUPPORTED;
    if (!remaining(body)) return AML_STATIC_UNSUPPORTED;
    ++body.p; /* FieldFlags */
    while (remaining(body)) {
        if (++aml_terms > AML_TERM_LIMIT) return AML_STATIC_NO_SPACE;
        if (*body.p == 0) ++body.p; /* ReservedField */
        else {
            if (!name_char(*body.p, 0) || name(&body, scope, &path, false) != AML_STATIC_OK)
                return AML_STATIC_UNSUPPORTED;
            power_field(&path);
        }
        uint32_t bits;
        if (!encoded_length(&body, &bits)) return AML_STATIC_UNSUPPORTED;
    }
    return AML_STATIC_OK;
}

static aml_node_t *lookup(aml_catalog_t *catalog, const aml_path_t *path)
{
    for (unsigned i = 0; i < catalog->count; ++i)
        if (!memcmp(path->text, catalog->nodes[i].device.path, path->len + 1))
            return &catalog->nodes[i];
    return NULL;
}

static aml_node_t *touch(aml_catalog_t *catalog, const aml_path_t *path, uint64_t source)
{
    aml_node_t *node = lookup(catalog, path);
    if (!node) {
        if (catalog->count == AML_STATIC_DEVICE_LIMIT) return NULL;
        node = &catalog->nodes[catalog->count++];
        memset(node, 0, sizeof(*node));
        memcpy(node->device.path, path->text, path->len + 1);
        node->device.source = source;
    }
    node->device.last_source = source;
    return node;
}

static unsigned attribute(const char *tag)
{
    if (!memcmp(tag, "_HID", 4)) return AML_HID;
    if (!memcmp(tag, "_UID", 4)) return AML_UID;
    if (!memcmp(tag, "_ADR", 4)) return AML_ADR;
    if (!memcmp(tag, "_STA", 4)) return AML_STA;
    if (!memcmp(tag, "_CRS", 4)) return AML_CRS;
    if (!memcmp(tag, "_DEP", 4)) return AML_DEP;
    return 0;
}

static bool predefined(const aml_path_t *path)
{
    if (path->len == 1) return true;
    if (path->len != 5) return false;
    const char *tag = path->text + 1;
    return !memcmp(tag, "_SB_", 4) || !memcmp(tag, "_GPE", 4) ||
           !memcmp(tag, "_PR_", 4) || !memcmp(tag, "_SI_", 4) || !memcmp(tag, "_TZ_", 4);
}

static aml_static_status_t assign(aml_node_t *node, const aml_path_t *path,
                                  unsigned field, const aml_value_t *v)
{
    aml_static_device_t *d = &node->device;
    if (!v) return AML_STATIC_UNSUPPORTED;
    switch (field) {
    case AML_HID: return identity(v, true, d->hid);
    case AML_UID: return identity(v, false, d->uid);
    case AML_ADR:
        if (!is_integer(v->opcode)) return AML_STATIC_UNSUPPORTED;
        d->address = v->number;
        d->has_address = true;
        return AML_STATIC_OK;
    case AML_STA:
        if (!is_integer(v->opcode)) return AML_STATIC_UNSUPPORTED;
        if (v->number > UINT32_MAX) return AML_STATIC_INVALID;
        return (v->number & 3) == 3 ? AML_STATIC_OK : AML_STATIC_DISABLED;
    case AML_CRS:
        return v->opcode == 0x11 ? resources(d, v->data) : AML_STATIC_UNSUPPORTED;
    case AML_DEP:
        return v->opcode == 0x12 ? dependencies(node, path, v->data) : AML_STATIC_UNSUPPORTED;
    default: return AML_STATIC_UNSUPPORTED;
    }
}

/* A method is an opaque, length-delimited declaration. A device that needs
 * one is reported but never given partially decoded claims. */
static aml_static_status_t property(aml_catalog_t *catalog, const aml_path_t *scope, aml_path_t *path,
                                    const aml_value_t *v, uint64_t source)
{
    const char *tag = path->text + path->len - 4;
    unsigned field = attribute(tag);
    if (!parent(path) || predefined(path) || (!field && v)) return AML_STATIC_OK;
    aml_node_t *node = touch(catalog, path, source);
    if (!node) return AML_STATIC_NO_SPACE;
    if (node->fields & field) {
        node->device.status = AML_STATIC_CONFLICT;
    } else {
        aml_static_status_t status = assign(node, scope, field, v);
        if (node->device.status == AML_STATIC_OK) node->device.status = status;
    }
    node->fields |= field;
    return AML_STATIC_OK;
}

/* Some firmware publishes several local names for the same resource
 * template. Consume only aliases immediately following that Name, in a
 * predefined non-root scope. Neither operand may be a reserved name, a
 * method, an alias chain, or any path that can reach the root. These
 * aliases are opaque to both power evaluation and device assignment. */
static aml_static_status_t local_aliases(aml_span_t *s, const aml_path_t *scope,
                                         const uint8_t *tag)
{
    if (scope->len == 1 || !predefined(scope) || *tag == '_' || !name_char(*tag, 0))
        return AML_STATIC_UNSUPPORTED;
    uint32_t aliases[16], original = little(tag, 4);
    unsigned count = 0;
    do {
        if (++aml_terms > AML_TERM_LIMIT || count == 16) return AML_STATIC_NO_SPACE;
        ++s->p;
        if (remaining(*s) < 8) return AML_STATIC_INVALID;
        if (little(s->p, 4) != original || s->p[4] == '_' || !name_char(s->p[4], 0))
            return AML_STATIC_UNSUPPORTED;
        for (unsigned i = 1; i < 4; ++i)
            if (!name_char(s->p[4 + i], i)) return AML_STATIC_INVALID;
        uint32_t target = little(s->p + 4, 4);
        if (target == original) return AML_STATIC_CONFLICT;
        for (unsigned i = 0; i < count; ++i)
            if (aliases[i] == target) return AML_STATIC_CONFLICT;
        aliases[count++] = target;
        s->p += 8;
    } while (remaining(*s) && *s->p == 0x06);
    return AML_STATIC_OK;
}

static aml_static_status_t parse(aml_catalog_t *catalog, aml_span_t input, uint64_t source)
{
    unsigned depth = 0;
    aml_frames[0] = (aml_frame_t){input, {"\\", 1}, false};
    for (;;) {
        aml_frame_t *frame = &aml_frames[depth];
        aml_span_t *s = &frame->terms;
        if (!remaining(*s)) {
            if (!depth) return AML_STATIC_OK;
            --depth;
            continue;
        }
        if (++aml_terms > AML_TERM_LIMIT) return AML_STATIC_NO_SPACE;
        unsigned op = *s->p++;
        if (op == 0x5b) {
            if (!remaining(*s)) return AML_STATIC_INVALID;
            op = 0x5b00 | *s->p++;
        }
        aml_path_t path;
        aml_span_t body;
        aml_value_t v;
        aml_static_status_t status;
        switch (op) {
        case 0x10: case 0x5b82: /* Scope or Device */
        case 0x5b83: case 0x5b84: case 0x5b85: { /* Processor, PowerResource, ThermalZone */
            if (!package(s, &body)) return AML_STATIC_INVALID;
            status = name(&body, &frame->scope, &path, op == 0x10);
            if (status != AML_STATIC_OK) return status;
            if (depth == AML_SCOPE_LIMIT) return AML_STATIC_NO_SPACE;
            unsigned fixed = op == 0x5b83 ? 6 : op == 0x5b84 ? 3 : 0;
            if (remaining(body) < fixed) return AML_STATIC_INVALID;
            body.p += fixed;
            if (op != 0x10) power_opaque(&path);
            else if (path.len > 1) {
                power_symbol_t *sym = power_slot(&path);
                if (sym) sym->nested = true;
            }
            if (op == 0x5b82 && !frame->sleep_only) {
                aml_node_t *node = touch(catalog, &path, source);
                if (!node) return AML_STATIC_NO_SPACE;
                if (node->fields & AML_DEVICE) node->device.status = AML_STATIC_CONFLICT;
                node->fields |= AML_DEVICE;
            }
            /* Also check absolute root declarations inside non-device scopes,
             * without adding those objects to the device inventory. */
            aml_frames[++depth] = (aml_frame_t){body, path, frame->sleep_only || op >= 0x5b83};
            break;
        }
        case 0x08: { /* Name */
            const uint8_t *tag = s->p;
            status = name(s, &frame->scope, &path, false);
            if (status != AML_STATIC_OK) return status;
            const uint8_t *start = s->p;
            status = value(s, &v);
            if (status != AML_STATIC_OK) return status;
            if (v.opcode == 0x11 && remaining(*s) && *s->p == 0x06) {
                status = local_aliases(s, &frame->scope, tag);
                if (status != AML_STATIC_OK) return status;
            }
            unsigned type = is_integer(v.opcode) ? POWER_INTEGER :
                            v.opcode == 0x12 || v.opcode == 0x13 ? POWER_PACKAGE : POWER_OPAQUE;
            power_declare(&path, frame->scope.len == 1, type, (aml_span_t){start, s->p});
            if (frame->sleep_only) break;
            status = property(catalog, &frame->scope, &path, &v, source);
            if (status != AML_STATIC_OK) return status;
            break;
        }
        case 0x14: /* Method */
            if (!package(s, &body)) return AML_STATIC_INVALID;
            status = name(&body, &frame->scope, &path, false);
            if (status != AML_STATIC_OK) return status;
            power_declare(&path, frame->scope.len == 1, POWER_METHOD, body);
            if (!remaining(body)) {
                if (path.len == 5 && (!memcmp(path.text + 1, "_TTS", 4) ||
                                      !memcmp(path.text + 1, "_PTS", 4))) break;
                return AML_STATIC_INVALID;
            }
            if (frame->sleep_only) break;
            status = property(catalog, &frame->scope, &path, NULL, source);
            if (status != AML_STATIC_OK) return status;
            break;
        case 0x5b80: case 0x5b01: case 0x5b02: case 0x15: {
            /* OperationRegion with constant operands, Mutex, Event, External. */
            status = name(s, &frame->scope, &path, false);
            if (status != AML_STATIC_OK) return status;
            unsigned fixed = op == 0x15 ? 2 : op == 0x5b02 ? 0 : 1;
            if (remaining(*s) < fixed) return AML_STATIC_INVALID;
            if (op == 0x15) power_external(&path, s->p[0], s->p[1]);
            else power_opaque(&path);
            /* A SystemMemory region can use a prior, unambiguous root
             * integer. This describes a range only, never maps or reads it.
             * Other spaces still require literal operands. */
            bool memory = op == 0x5b80 && *s->p == 0;
            s->p += fixed;
            if (op == 0x5b80) {
                uint64_t operands[2];
                bool named = false;
                for (unsigned i = 0; i < 2; ++i) {
                    if (memory && remaining(*s) && !is_integer(*s->p)) {
                        named = true;
                        status = power_number(s, frame->scope.len == 1, true, &operands[i]);
                    } else status = number(s, &operands[i]);
                    if (status != AML_STATIC_OK) return status;
                }
                if (named && (!operands[1] || operands[0] >= PHYSICAL_ADDRESS_LIMIT ||
                              operands[1] > PHYSICAL_ADDRESS_LIMIT - operands[0]))
                    return AML_STATIC_INVALID;
            }
            break;
        }
        case 0x5b81: case 0x5b86: case 0x5b87: /* Field, IndexField, BankField */
            if (!package(s, &body) || !remaining(body)) return AML_STATIC_INVALID;
            if (frame->scope.len == 1) {
                status = root_fields(&frame->scope, op, body);
                if (status == AML_STATIC_NO_SPACE) return status;
                if (status != AML_STATIC_OK) power.unknown_fields = true;
            }
            break;
        case 0xa0: /* Compiler wrapper for declarations in If (Zero). */
            if (!package(s, &body) || !remaining(body)) return AML_STATIC_INVALID;
            if (*body.p != 0) return AML_STATIC_UNSUPPORTED;
            break;
        case 0xa3: /* Noop */
            break;
        default: return AML_STATIC_UNSUPPORTED;
        }
    }
}

/* A single relative NameSeg can search enclosing scopes. Resolve it only
 * after all SSDT contributions are present. Explicit paths stay literal. */
static void resolve_reference(aml_catalog_t *catalog, char *target)
{
    aml_path_t path = {0};
    while (target[path.len]) ++path.len;
    memcpy(path.text, target, path.len + 1);
    char segment[4];
    memcpy(segment, path.text + path.len - 4, 4);
    while (true) {
        aml_node_t *provider = lookup(catalog, &path);
        if (provider && (provider->fields & AML_DEVICE)) {
            memcpy(target, path.text, path.len + 1);
            return;
        }
        if (!parent(&path) || !parent(&path)) return;
        if (path.len > 1) path.text[path.len++] = '.';
        memcpy(path.text + path.len, segment, 4);
        path.len += 4;
        path.text[path.len] = 0;
    }
}

void aml_static_begin(void)
{
    unsigned expected = AML_NEW;
    if (__atomic_compare_exchange_n(&aml_state, &expected, AML_BUILDING, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        power_begin();
}

aml_static_status_t aml_static_feed(const uint8_t *body, uint32_t bytes, uint64_t source)
{
    if (__atomic_load_n(&aml_state, __ATOMIC_RELAXED) != AML_BUILDING)
        return AML_STATIC_INCOMPLETE;
    aml_static_status_t status;
    if (!source || (!body && bytes)) status = AML_STATIC_INVALID;
    else if (aml_tables == AML_TABLE_LIMIT || bytes > ACPI_TABLE_BYTE_LIMIT ||
             bytes > AML_TOTAL_BYTES - aml_bytes) status = AML_STATIC_NO_SPACE;
    else {
        ++aml_tables;
        aml_bytes += bytes;
        if (!bytes) return AML_STATIC_OK;
        aml_catalog_t *base = &aml_catalogs[aml_current];
        aml_catalog_t *next = &aml_catalogs[aml_current ^ 1u];
        next->count = base->count;
        memcpy(next->nodes, base->nodes, base->count * sizeof(aml_node_t));
        status = parse(next, (aml_span_t){body, body + bytes}, source);
        if (status == AML_STATIC_OK) aml_current ^= 1u;
    }
    /* An unparsed table could have supplied a second root sleep object. */
    if (status != AML_STATIC_OK && aml_failure == AML_STATIC_OK) aml_failure = status;
    return status;
}

void aml_static_finish(void)
{
    if (__atomic_load_n(&aml_state, __ATOMIC_RELAXED) != AML_BUILDING) return;
    aml_catalog_t *catalog = &aml_catalogs[aml_current];
    catalog->sleep = aml_failure == AML_STATIC_OK ? power_finish(catalog) : aml_failure;
    for (unsigned i = 0; i < catalog->count; ++i) {
        aml_node_t *node = &catalog->nodes[i];
        aml_static_device_t *d = &node->device;
        if (d->status == AML_STATIC_OK &&
            (!(node->fields & AML_DEVICE) || (!d->hid[0] && !d->has_address)))
            d->status = AML_STATIC_INCOMPLETE;
        for (unsigned j = 0; j < d->dependency_count && d->status == AML_STATIC_OK; ++j) {
            if (node->search & (1u << j)) resolve_reference(catalog, d->dependencies[j]);
            for (unsigned k = 0; k < j; ++k) {
                unsigned n = 0;
                while (d->dependencies[j][n]) ++n;
                if (!memcmp(d->dependencies[j], d->dependencies[k], n + 1))
                    d->status = AML_STATIC_CONFLICT;
            }
        }
        if (d->status != AML_STATIC_OK) {
            d->resource_count = d->dependency_count = 0;
            memset(d->resources, 0, sizeof(d->resources));
            memset(d->dependencies, 0, sizeof(d->dependencies));
        }
    }
    __atomic_store_n(&aml_state, AML_PUBLISHED, __ATOMIC_RELEASE);
}

unsigned aml_static_count(void)
{
    return __atomic_load_n(&aml_state, __ATOMIC_ACQUIRE) == AML_PUBLISHED ?
           aml_catalogs[aml_current].count : 0;
}

const aml_static_device_t *aml_static_at(unsigned index)
{
    return index < aml_static_count() ? &aml_catalogs[aml_current].nodes[index].device : NULL;
}

aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b)
{
    if (!a || !b) return AML_STATIC_INVALID;
    *a = *b = 0;
    if (__atomic_load_n(&aml_state, __ATOMIC_ACQUIRE) != AML_PUBLISHED)
        return AML_STATIC_INCOMPLETE;
    if (aml_failure != AML_STATIC_OK) return aml_failure;
    const aml_catalog_t *catalog = &aml_catalogs[aml_current];
    if (catalog->sleep == AML_STATIC_OK) {
        *a = catalog->type_a;
        *b = catalog->type_b;
    }
    return catalog->sleep;
}

const char *aml_static_status_name(aml_static_status_t status)
{
    switch (status) {
    case AML_STATIC_OK: return "ok";
    case AML_STATIC_ABSENT: return "absent";
    case AML_STATIC_UNSUPPORTED: return "unsupported";
    case AML_STATIC_CONFLICT: return "conflict";
    case AML_STATIC_NO_SPACE: return "no_space";
    case AML_STATIC_DISABLED: return "disabled";
    case AML_STATIC_INCOMPLETE: return "incomplete";
    default: return "invalid";
    }
}
