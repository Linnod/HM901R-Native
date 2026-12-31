// Stock 40A IMG 90D22..913CA. Compare SDK AudioControl.c:1279..1626.
// The caller supplies three bytes of an 8.3 alias, with no trailing NUL.
#include "../media/music_file.h"
#include "../core/board.h"
#include "string.h"
#define REG(a) (*(volatile unsigned *)(a))
#include "../sys/watchdog.h"
#include "../decoders/codec.h"

enum { PROBE_BLOCK=512, PROBE_BLOCKS=8, ZERO_BLOCKS=16 };
typedef struct {
    MusicFile *file;
    int failed;
} Probe;

static unsigned read_block(uint8_t *block, Probe *probe)
{
    unsigned got;
    if (!probe->failed && music_file_read(probe->file,block,PROBE_BLOCK,&got)) {
        decoder_clock_probe(block,got,probe->file->size);
        return got;
    }
    probe->failed=1;
    return 0;
}

static void seek_block(unsigned offset, Probe *probe)
{
    if (!music_file_seek(probe->file,offset)) probe->failed=1;
}

static int all_zero(const uint8_t *data,unsigned size)
{
    while (size--) if (*data++) return 0;
    return 1;
}

// Stock IMG 0405A0 and 059437. Compare the projected alias literally.
// AAC-family extensions require a positive container or ADTS probe.
static unsigned by_extension(const uint8_t *extension)
{
    static const char keys[]="MP1MP2MP3WMAWAVAPEFLAAACM4AOGGFK43GPDFFDSFAIF";
    static const uint8_t codecs[]={MP3_ID,MP3_ID,MP3_ID,WMA_ID,WAV_ID,APE_ID,FLAC_ID,
                                  AAC_ID,AAC_ID,OGG_ID,AAC_ID,AAC_ID,DFF_ID,DSF_ID,AIFF_ID};
    _Static_assert(sizeof keys==3*sizeof codecs+1,"extension triples");
    for (unsigned i=0;i<sizeof codecs;i++)
        if (!memcmp(extension,keys+i*3,3)) return codecs[i];
    return 255;
}

int playable_alias(const uint8_t *row)
{
    return row[0]!=0xe5 && row[0]!='.' && !(row[11]&0x1e) && by_extension(row+8)!=255;
}


#include "../media/bytes.h"
#define MP3 TAG('M', 'P', '3')
#define AAC TAG('A', 'A', 'C')
#define M4A TAG('M', '4', 'A')

// Stock confirms ADTS by checking the next three frame boundaries.
static uint32_t adts(uint8_t *block, Probe *handle, const uint8_t *p, uint32_t offset) {
    for (unsigned i = 0; i < 3; ++i) {
        unsigned length = (be32(p + 2) >> 5) & 0x1FFF;
        if (!length)
            return MP3;
        offset += length;
        p = block;
        seek_block(offset, handle);
        if (read_block(block, handle) < 6 || p[0] != 255 || (p[1] & 0xF0) != 0xF0 ||
            (p[3] & 3) == 3)
            return MP3;
    }
    return AAC;
}

// Walk top-level boxes to find moov (handles both faststart and tail moov),
// then scan forward inside moov for stsd -> mp4a / alac.
static uint32_t mp4(uint8_t *block, Probe *handle, const uint8_t *p, unsigned n) {
    uint32_t pos = 0;
    int in_moov = 0;
    for (unsigned hops = 0; hops < 64u; hops++) {
        if (in_moov) {
            for (unsigned i = 0; i + 20u <= n; i++) {
                if (le32(p + i) == FOUR('s', 't', 's', 'd')) {
                    uint32_t codec = le32(p + i + 16);
                    if (codec == FOUR('m', 'p', '4', 'a')) return AAC;
                    if (codec == FOUR('a', 'l', 'a', 'c')) return M4A;
                }
            }
            if (n < 512u) break;
            pos += n - 20u;
        } else {
            if (n < 8u) break;
            uint32_t sz = be32(p);
            uint32_t tag = le32(p + 4);
            if (tag == FOUR('m', 'o', 'o', 'v')) {
                in_moov = 1;
                pos += 8u;
            } else {
                if (sz < 8u) break;
                pos += sz;
            }
        }
        seek_block(pos, handle);
        n = read_block(block, handle);
        p = block;
    }
    return 0;
}

static __attribute__((noinline)) uint32_t probe_stream(Probe *handle) {
    uint8_t block[PROBE_BLOCK];
    unsigned n = read_block(block, handle);
    uint32_t skip = 0, id = 0;
    const uint8_t *p = block;
    // Synchsafe ID3v2 size. Keep the offset for the ADTS frame seeks.
    if (n >= 10 && (le32(p) & 0xFFFFFF) == TAG('I', 'D', '3') && p[4] != 255 &&
        !(le32(p + 6) & 0x80808080u)) {
        skip = (p[6] << 21) | (p[7] << 14) | (p[8] << 7) | p[9];
        if (skip) {
            skip += 10;
            if (skip > PROBE_BLOCK - 18 || skip > n) {
                seek_block(skip, handle);
                n = read_block(block, handle);
            } else {
                p += skip;
                n -= skip;
            }
        }
    }

    // Allow up to 8 KiB of zero padding after ID3. This fits comfortably
    // inside the MP3 worker's sync window. Never scan those bytes for tags.
    for (unsigned zeros = 0; n && all_zero(p, n); ++zeros) {
        if (zeros == ZERO_BLOCKS || handle->file->position == handle->file->size) {
            handle->failed = 1;
            return 0;
        }
        p = block;
        n = read_block(block, handle);
        kick();
    }

    // Keep the expensive byte-wise search independently bounded.
    unsigned blocks = 1;
    while (n) {
        // Do not inspect the next stack slot to complete a trailing signature.
        uint32_t tag = n >= 4 ? le32(p) : n == 3 ? TAG(p[0], p[1], p[2]) :
                       n == 2 ? TAG(p[0], p[1], 0) : 0;
        if ((tag & 0xFFFFFF) == TAG(0x30, 0x26, 0xB2))
            id = TAG('W', 'M', 'A');
        else if ((tag & 0xE0FF) == 0xE0FF && (n <= 15 || p[15] != 'a') &&
                 (n <= 16 || p[16] != 'a') && (n <= 17 || p[17] != 'c'))
            id = n >= 6 ? adts(block, handle, p, skip) : MP3;
        else if (n >= 8 && le32(p + 4) == FOUR('f', 't', 'y', 'p'))
            id = mp4(block, handle, p, n);
        else if (n >= 18 && p[9] == 0 && le32(p + 10) == FOUR(0, 'l', 'i', 'b') &&
                 le32(p + 14) == FOUR('f', 'a', 'a', 'c'))
            id = AAC;
        else if (tag == FOUR('R', 'I', 'F', 'F'))
            id = TAG('W', 'A', 'V');
        else if (tag == FOUR('f', 'L', 'a', 'C'))
            id = TAG('F', 'L', 'A');
        else if ((tag & 0xFFFFFF) == TAG('M', 'A', 'C'))
            id = TAG('A', 'P', 'E');
        else if (tag == FOUR('O', 'g', 'g', 'S'))
            id = TAG('O', 'G', 'G');
        else if (tag == FOUR('F', 'R', 'M', '8') || tag == FOUR('D', 'S', 'D', ' '))
            id = tag == FOUR('F', 'R', 'M', '8') ? TAG('D','F','F') : TAG('D','S','F');
        else if (n >= 12 && tag == FOUR('F', 'O', 'R', 'M') &&
                 (le32(p + 8) == FOUR('A', 'I', 'F', 'F') ||
                  le32(p + 8) == FOUR('A', 'I', 'F', 'C')))
            id = TAG('A', 'I', 'F');
        else {
            ++p;
            if (!--n) {
                if (++blocks > PROBE_BLOCKS) {
                    handle->failed = 1;
                    return 0;
                }
                p = block;
                n = read_block(block, handle);
                if (n != PROBE_BLOCK)
                    break;
            }
            kick();
            continue;
        }
        break;
    }
    return id;
}

unsigned music_probe(MusicFile *file, const uint8_t extension[3])
{
    Probe probe={file,0};
    uint32_t id=probe_stream(&probe);
    if (probe.failed || !music_file_seek(file,0)) return 255;
    if (id==M4A) return ALAC_ID;
    if (id==AAC) return AAC_ID;
    unsigned codec=by_extension(id ? (const uint8_t *)&id : extension);
    return codec==AAC_ID ? 255 : codec;
}
