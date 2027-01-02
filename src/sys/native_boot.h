/* ABI 2 keeps the low resident and handoff intact until confirmation. */
static volatile word *active_boot;
static int load_native(word slot)
{
    word *n = (word *)APP;
    word lba = FULL_SLOT(slot) + 1;
    if (!read_sector(lba, n) || n[0] != 0x31414e4c || n[1] != 2 ||
        n[2] <= 512 || n[2] > BANK_SECTORS*512 || !n[3] || n[3] > 8 ||
        !(n[4]&1)) return 0;
    for (word i = 6+3*n[3]; i < 128; i++) if (n[i]) return 0;
    word end = 0x03020000, pos = 512, executable = 0;
    const word limit = 0x03090000;
    for (word i = 0; i < n[3]; i++) {
        const word *d = n+6+3*i;
        word addr = d[0], size = d[1], mem = d[2];
        if (((addr|size|mem)&3) || addr < end || addr >= limit ||
            !size || size > mem || mem > limit-addr || size > n[2]-pos) return 0;
        end = addr+mem;
        pos += size;
        if (n[4] >= addr && n[4] < addr+size) executable = 1;
    }
    if (pos != n[2] || !executable) return 0;
    word sum = 0;
    pos = 512;
    for (word i = 0; i < n[3]; i++) {
        const word *d = n+6+3*i;
        volatile word *out = (volatile word *)d[0];
        for (word j = 0; j < d[2]; j+=4) {
            word value = 0;
            if (j < d[1]) {
                if (!(pos & 511) && !read_sector(lba + pos/512, buffer)) return 0;
                value = buffer[(pos & 511)/4];
                pos += 4;
            }
            out[j/4] = value;
        }
        sum = crc_bytes(sum, (const void *)d[0], d[1]);
        progress(pos/512);
    }
    return sum == n[5];
}

/* Clear the body first. With its header still present a reset or failed
   readback resumes cleanup on the next GOOD boot. Preserve a new upload. */
static int retire_stage(void)
{
    if (!read_sector(FULL_STAGE, page)) return 0;
    if (!full_valid(page) || !same_packet(header, page)) return 1;
    for (word i = 0; i < WORDS; ++i) buffer[i] = 0;
    word end = header[6]/512;
    for (word i = 1; i < end;) {
        word n = end-i >= 16 ? 16 : 1;
        if (!transfer(MMC, n == 16 ? 25 : 24, FULL_STAGE+i, buffer) ||
            !transfer(MMC, n == 16 ? 18 : 17, FULL_STAGE+i, verify)) return 0;
        for (word j = 0; j < n*128; ++j) if (verify[j]) return 0;
        i += n;
    }
    if (!transfer(MMC, 24, FULL_STAGE, buffer) || !read_sector(FULL_STAGE, page)) return 0;
    for (word i = 0; i < 128; i++) if (page[i]) return 0;
    return 1;
}

static int retire_delivery(void)
{
    checkpoint(B_STAGE,header[14],header[6]);
    int clean = retire_stage();
    record(clean ? B_STAGE_DONE : B_FAILURE,B_STAGE,header[14]);
    if (header[14] != SOURCE_CARD) return clean;
    word size = open_image();
    record(B_IMAGE,size,fs.first);
    if (size == ~0u || !fs.spc) return 0;
    if (size != header[6]) return clean;
    full_card = size;
    if (!packet(0, page)) return 0;
    if (!full_valid(page) || !same_packet(header, page)) return clean;
    return verify_packet() && unlink_image(verify) && clean;
}

/* The loader owns the card through confirmation and delivery cleanup.
   The callback signature is part of ABI 2. */
static int confirm_delivery(word retired)
{
    (void)retired;
    volatile word *boot = active_boot;
    record(B_CONFIRM,boot[1],boot[3]);
    word lba = FULL_SLOT(boot[1]);
    if (boot[1] > 1 || !read_sector(lba, page)) return 0;
    for (word i = 0; i < 128; i++) if (header[i] != page[i]) return 0;
    if (!header[15]) return 1;
    if (header[4] == OTA_TRIAL) {
        header[4] = OTA_GOOD;
        if (!persist(lba, header)) return 0;
        checkpoint(B_GOOD,boot[1],header[3]);
        success_led();
        restore_led(original);
    }
    /* Keep TIMER0 continuous across all card writes. The first sample
       after re-enabling it can precede the counter reload. */
    int clean = retire_delivery();
    if (!clean) return 2;
    header[15] = 0;
    if (!persist(lba, header)) return 2;
    boot[6] = 0;
    return 1;
}

static int native_ready(word retired)
{
    int promoted=header[4]==OTA_TRIAL;
    int result=confirm_delivery(retired);
    checkpoint(result==1 ? B_RECEIPT : B_FAILURE,B_RECEIPT,result);
    if (promoted) TIMER_CONTROL=0;
    return result;
}

__attribute__((noreturn)) static void enter_native(volatile word *boot)
{
    active_boot = boot;
    boot[8] = (word)native_ready;
    boot[9] = 0;
    __asm__ volatile ("dsb\n isb" ::: "memory");
    ((void (*)(volatile word *))APP[4])(boot);
    stop(FAULT);
}
