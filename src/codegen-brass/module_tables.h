#pragma once

#include "codegen-brass/elem_cells.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "il/il.h"

#include <cstdint>

namespace bronze::codegen {

// The records of `module` that its instructions index (key constants, object
// literals, shape, prototype and member cells), as the translator reads them.
// The backend takes the site lists apart from these, since a companion has
// its own.
inline void setModuleRecords(il2mir::TranslatorOptions& options, const il::Module& module) {
    options.key_constants = module.keyConstants;
    options.template_site_count = module.templateSiteCount;
    options.shape_cell_count = static_cast<uint32_t>(module.shapeCells.size());
    options.number_slot_keys = module.numberSlotKeys;
    options.pretenure_sites = module.pretenureSites;
    options.object_literals.reserve(module.objectLiterals.size());
    for (const il::Module::ObjectLiteral& lit : module.objectLiterals) {
        options.object_literals.push_back({lit.keys, lit.inlineSlots});
    }
    options.proto_cells.reserve(module.protoCells.size());
    for (const il::Module::ProtoCell& c : module.protoCells) {
        options.proto_cells.push_back({c.fromCell, c.keyIndex, c.toCell, c.slot});
    }
    options.member_cells.reserve(module.memberCells.size());
    for (const il::Module::MemberCell& c : module.memberCells) {
        const uint32_t place = c.kind == il::Module::MemberKind::Data ? c.callee : 0;
        options.member_cells.push_back({static_cast<uint32_t>(c.kind), c.keyIndex, c.group, c.groupSize, place});
    }
}

// Everything a whole module needs to translate: its records and its sites.
inline void setModuleTables(il2mir::TranslatorOptions& options, const il::Module& module) {
    setModuleRecords(options, module);
    options.ic_site_count = module.icSiteCount;
    options.method_ic_sites = module.methodIcSites();
    options.elem_cell_sites = elemCellSites(module);
}

} // namespace bronze::codegen
