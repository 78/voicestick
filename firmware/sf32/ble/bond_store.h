/* Included by the v2.5.2 connection manager built for this application. */
#pragma once

#define VS_BONDS_KEY "vs_bonds_v1"

bool voice_ble_is_owner_addr(const ble_gap_addr_t *peer);

static uint8_t load_voicestick_bonds(void)
{
    size_t n = sifli_nvds_flash_read(VS_BONDS_KEY, &g_bond_info, sizeof(g_bond_info));
    if (n == sizeof(g_bond_info))
        return NVDS_OK;
    memset(&g_bond_info, 0, sizeof(g_bond_info));
    if (n)
        return NVDS_FAIL;

    /* The original SDK stores arrays per field. Changing their length also
     * changes every subsequent offset. Import using the original ABI. */
    vs_legacy_pair_dev_t old;
    uint16_t len = sizeof(old);
    uint8_t status = sifli_nvds_read(SIFLI_NVDS_TYPE_CM, &len, (uint8_t *)&old);
    if (status != NVDS_OK || len != sizeof(old))
        return NVDS_FAIL;
#define IMPORT(field) memcpy(g_bond_info.field, old.field, sizeof(old.field))
    IMPORT(priority);
    IMPORT(fixed);
    IMPORT(peer_addr);
    IMPORT(ltk);
    IMPORT(local_irk);
    IMPORT(peer_irk);
    IMPORT(auth);
    IMPORT(ltk_present);
#ifdef BLE_CSRK_ENABLE
    IMPORT(local_csrk);
    IMPORT(peer_csrk);
    IMPORT(local_sign_counter);
    IMPORT(peer_sign_counter);
#endif
#undef IMPORT
    return NVDS_OK;
}

/* Reauthorizing an existing system bond need not create a fresh SMP bond.
 * The active owner can therefore have any priority. */
static int oldest_other_bond(void)
{
    int oldest = -1;
    for (int i = 0; i < MAX_PAIR_DEV; ++i)
        if (!voice_ble_is_owner_addr(&g_bond_info.peer_addr[i]) &&
            (oldest < 0 || g_bond_info.priority[i] > g_bond_info.priority[oldest]))
            oldest = i;
    return oldest;
}
