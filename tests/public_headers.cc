#include "auk.h"
#include "auk_catalog.h"
#include "auk_arrow.h"
#include "auk_agent.h"
#include <type_traits>

static_assert(std::is_standard_layout<auk_datum>::value);
static_assert(std::is_standard_layout<auk_schema>::value);
static_assert(std::is_standard_layout<ArrowArrayStream>::value);
static_assert(sizeof(auk_datum) == 16);

int main() {
    auk_catalog *catalog = nullptr;
    auk_status rc = auk_catalog_create(&catalog);
    if (rc != AUK_OK) return 1;
    auk_catalog_destroy(catalog);
    return 0;
}
