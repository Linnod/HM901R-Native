/* A single matching root is sufficient on the fast path. On first install
   verify both complete bootstrap copies before claiming any Stock data.
   Interrupted recovery may have left a mixed pair and a trimmed root. */
static int complete_slot(word slot);
static word provisioned;

static void make_root(word id)
{
    for (word j = 0; j < 128; j++) header[j] = 0;
    header[0] = FULL_MAGIC;
    header[1] = FULL_FAMILY;
    header[2] = FULL_END;
    header[3] = id;
    header[127] = ~id;
}

static int root_valid(const word *p)
{
    if (p[0]!=FULL_MAGIC || p[1]!=FULL_FAMILY || p[2]!=FULL_END ||
        !p[3] || p[127]!=~p[3]) return 0;
    for (word i=4;i<127;i++) if (p[i]) return 0;
    return 1;
}

static int provision(void)
{
    if (!read_sector(FULL_ROOT, page)) goto fail;
    if (root_valid(page)) {
        installation = page[3];
        return full_owned = 1;
    }
    if (card_error) goto fail;
    if (full_card) {
        if (!packet(0, page) || !valid_header(page) || page[4] ||
            page[6] != full_card || page[10] != PACK_FULL)
            goto fail;
        for (word i = 0; i < 128; ++i) header[i] = page[i];
        if (!verify_packet()) goto fail;
    }
    /* A damaged root is not permission to erase a committed application.
       An interrupted initial publication has no GOOD selectors. */
    for (word i = 0; i < 2; i++) {
        if (!read_sector(FULL_SLOT(i), page) ||
            (page[4] == OTA_GOOD && valid_header(page))) goto fail;
    }
    writing();
    if (!speed.active) {
        update_clock();
        if (!speed_mmc()) goto fail;
    }
    if (complete_slot(0) != 1 || complete_slot(1) != 1) goto fail;

    /* Only these selectors can publish an application, a staged transfer
       or a cached startup checksum. No payload reads or bulk formatting. */
    static const word selectors[] = { FULL_A, FULL_B, FULL_STAGE, FULL_END-2, FULL_END-1 };
    for (word j = 0; j < 128; j++) buffer[j] = 0;
    full_owned = 1;
    for (word i = 0; i < sizeof(selectors)/sizeof(*selectors); i++) {
        word lba = selectors[i];
        if (!transfer(MMC, 24, lba, buffer) || !read_sector(lba, verify)) goto fail;
        for (word j = 0; j < 128; j++) if (verify[j]) goto fail;
    }
    make_root(identity);
    if (!persist(FULL_ROOT, header)) goto fail;
    installation = identity;
    provisioned = 1;
    return 1;
fail:
    card_error = 1;
    return full_owned = 0;
}
