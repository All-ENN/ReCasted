#include "rcps4_resolve.h"

namespace rcps4::runtime {

const ImportEntry kImports[] = {
#include "import_table.inc"
};
const unsigned kImportCount = sizeof(kImports) / sizeof(kImports[0]);

} // namespace rcps4::runtime
