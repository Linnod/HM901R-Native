/* HM901R OTA 0001 hardware observation. RAM 03008060 is the total
   program allocation. RAM 03008064 is the independent image stride. */
#define BANK_START 0x2000u
#define BANK_SECTORS 0x4800u
#define BANK_END (BANK_START + 2 * BANK_SECTORS)
