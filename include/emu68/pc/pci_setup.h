/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Discover firmware host resources after relocation/global interrupt setup and
// before secondary startup. Tear down AML before preparing guest mappings and
// publish only installed windows. Supplied PCI nodes remain authoritative and
// unchanged; their CPU windows must resolve within firmware-owned bus resources.
// No native PCI device enumeration, BAR assignment or guest library services.
// Return with IRQs masked after successful setup. Any error must stop boot.
const char* pcSetupPci(void);

#ifdef __cplusplus
}
#endif
