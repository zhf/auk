#include "teal.h"
#include "teal_catalog.h"
#include "teal_arrow.h"
#include <type_traits>

static_assert(std::is_standard_layout<teal_datum>::value);
static_assert(std::is_standard_layout<teal_schema>::value);
static_assert(std::is_standard_layout<ArrowArrayStream>::value);
static_assert(sizeof(teal_datum) == 16);

int main() {
    teal_catalog *catalog = nullptr;
    teal_status rc = teal_catalog_create(&catalog);
    if (rc != TEAL_OK) return 1;
    teal_catalog_destroy(catalog);
    return 0;
}
