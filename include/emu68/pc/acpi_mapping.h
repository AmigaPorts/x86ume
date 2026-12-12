/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Native firmware-discovery lifetime, on the BSP only. The native heap and
// retained firmware tree must already exist. Keep that tree, active page tables
// and CPU cache settings stable until End succeeds; no guest execution or
// concurrent mapping changes are permitted. The callbacks borrow the permanent
// physical window. Cache preparation requires single-CPU boot after mmu_init
// and final kernel relocation; during that phase,
// they may split existing aliases and make reserved/device pages consistently
// UC. They preserve frames/permissions and never introduce new aliases. These
// corrections remain in place after unmap (also if a later page of a request
// fails); an allocation failure before preparation changes no mappings.
// Begin captures this CPU's cache settings and CR3; nested Begin is an error.
// End refuses while any successful uacpi_kernel_map remains unmatched. Quiesce
// interpreter work and release all its mappings before ending the lifetime.
// NULL means success, otherwise an explanatory constant string is returned.
const char* pcAcpiBeginMappings(void);
const char* pcAcpiEndMappings(void);

#ifdef __cplusplus
}
#endif
