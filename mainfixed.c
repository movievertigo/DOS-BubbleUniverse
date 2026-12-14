#include <stdint.h>
#include <string.h>
#include <dpmi.h>
#include <go32.h>
#include <sys/nearptr.h>
#include "sintable.h"

#define CURVECOUNT 256
#define CURVESTEP 4
#define ITERATIONS 256

#define SCREENWIDTH 320
#define SCREENHEIGHT 200
#define SCREENBUFFER 0xA0000
#define SCREENBUFFERSIZE (SCREENWIDTH*SCREENHEIGHT)

#define INITANIMSPEED 8
#define SCALEINSPEED 257
#define SCALEOUTSPEED 255
#define ASPECTMUL 307
#define MOVESPEED (64*(SCREENHEIGHT<<8))
#define ANIMSPEEDCHANGE 1

#define PI 3.1415926535897932384626433832795
#define SINTABLEPOWER 14
#define SINTABLEENTRIES (1<<SINTABLEPOWER)
#define SINTABLEMAXVAL 0x0a30
#define SCALETABLEENTRIES (SINTABLEMAXVAL*4+1)
#define ANG1INC ((int32_t)((CURVESTEP * SINTABLEENTRIES) / 235))
#define ANG2INC ((int32_t)((CURVESTEP * SINTABLEENTRIES) / (2*PI)))
#define SCALEMUL ((int32_t)(SCREENHEIGHT*PI/2))

#define DIRTY 0x01010101

#define KEY_ESCAPE      0x01
#define KEY_MINUS       0x0C
#define KEY_EQUAL       0x0D
#define KEY_BACKSPACE   0x0E
#define KEY_RETURN      0x1C
#define KEY_SLASH       0x35
#define KEY_SPACE       0x39
#define KEY_HOME        0x47
#define KEY_LEFT        0x4B
#define KEY_RIGHT       0x4D
#define KEY_END         0x4F
#define KEY_UP          0x48
#define KEY_DOWN        0x50

#define STRINGIZE_INTERNAL(s) #s
#define STRINGIZE(s) STRINGIZE_INTERNAL(s)

int32_t sinTable[SINTABLEENTRIES+SINTABLEMAXVAL*4] __attribute__((aligned(16)));
int16_t scaleXTable[SCALETABLEENTRIES] __attribute__((aligned(16)));
int16_t scaleYTable[SCALETABLEENTRIES] __attribute__((aligned(16)));
uint8_t backBuffer[65536] __attribute__((aligned(16)));
uint8_t* screenBuffer;


// Reduce exe size by defining these functions as empty
// See https://www.delorie.com/djgpp/v2faq/faq8_14.html
void __crt0_load_environment_file(char *progname) { }
char **__crt0_glob_function(char *arg) { return 0; }
void __crt0_setup_arguments(void) { }

void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

uint8_t inb(uint16_t port) {
    uint8_t result;
    __asm__ volatile ("inb %1, %0" : "=a"(result) : "Nd"(port));
    return result;
}

void vsync(void) { while (inb(0x3DA) & 0x08) {} while (!(inb(0x3DA) & 0x08)) {} }

void* clearBuffer(void* buffer, uint32_t value, uint32_t dwordCount) { __asm__ volatile ("rep stosl" : "+D"(buffer), "+c"(dwordCount) : "a"(value) : "memory"); return buffer; }
void* clearBuffer16(void* buffer, uint16_t value, uint32_t wordCount) { __asm__ volatile ("rep stosw" : "+D"(buffer), "+c"(wordCount) : "a"(value) : "memory"); return buffer; }
void copyBuffer(void* src, void* dst, uint32_t dwordCount) { __asm__ volatile ("rep movsl" : "+D"(dst), "+S"(src),"+c"(dwordCount) : : "memory"); }
void setPaletteEntry(uint8_t i, uint8_t r, uint8_t g, uint8_t b) { outb(0x3C8, i); outb(0x3C9, r); outb(0x3C9, g); outb(0x3C9, b); }

void expandSinTable()
{
    for (int i = 0; i < SINTABLEENTRIES/4; ++i)
    {
        sinTable[i] = sinTable[SINTABLEENTRIES/2 - i - 1] = (SINTABLEMAXVAL + compactsintable[i]) * 2;
        sinTable[SINTABLEENTRIES/2 + i] = sinTable[SINTABLEENTRIES - i - 1] = (SINTABLEMAXVAL - compactsintable[i]) * 2;
    }
    for (int i = 0; i < SINTABLEENTRIES; ++i)
    {
        *((int16_t*)(sinTable+i)+1) = *(int16_t*)(sinTable+((i+SINTABLEENTRIES/4)%SINTABLEENTRIES));
    }
    for (int i = SINTABLEENTRIES-1; i >= 0; --i)
    {
        sinTable[i + SINTABLEMAXVAL*2] = sinTable[i];
    }
    copyBuffer(sinTable + SINTABLEENTRIES, sinTable, SINTABLEMAXVAL*2);
    copyBuffer(sinTable + SINTABLEMAXVAL*2, sinTable + SINTABLEENTRIES + SINTABLEMAXVAL*2, SINTABLEMAXVAL*2);
}

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define OPTIMIZER_HIDE_VAR(var) __asm__ ("" : "=r" (var) : "0" (var)) // Used here to force the compiler to emmit the orl instruction instead of a movl + testl
#define MOVEBLOCK(OFFSET) val |= *(src+OFFSET); if (unlikely(val)) { if (unlikely(val == DIRTY)) { *(dst+OFFSET) = 0; *(src+OFFSET) = 0; } else { *(dst+OFFSET) = val; *(src+OFFSET) = DIRTY; } val = 0; OPTIMIZER_HIDE_VAR(val); }
void moveScreenBuffer()
{
    uint32_t* src = (uint32_t*)backBuffer;
    uint32_t* end = src + SCREENBUFFERSIZE/4;
    uint32_t* dst = (uint32_t*)screenBuffer;
    uint32_t val = 0;

    for (; src < end; src += 16, dst += 16)
    {
        MOVEBLOCK(0x0); MOVEBLOCK(0x1); MOVEBLOCK(0x2); MOVEBLOCK(0x3);
        MOVEBLOCK(0x4); MOVEBLOCK(0x5); MOVEBLOCK(0x6); MOVEBLOCK(0x7);
        MOVEBLOCK(0x8); MOVEBLOCK(0x9); MOVEBLOCK(0xA); MOVEBLOCK(0xB);
        MOVEBLOCK(0xC); MOVEBLOCK(0xD); MOVEBLOCK(0xE); MOVEBLOCK(0xF);
    }
}

void calcScaleTables(int32_t smX, int32_t smY, int32_t xOff, int32_t yOff)
{
    int32_t start = (SINTABLEMAXVAL * 2) - xOff / smX;
    int32_t end = start + (SCREENWIDTH << SINTABLEPOWER) / smX;
    if (xOff < 0) { start++; }
    start = start < 0 ? 0 : (start > SCALETABLEENTRIES ? SCALETABLEENTRIES : start);
    end = end < 0 ? 0 : (end > SCALETABLEENTRIES ? SCALETABLEENTRIES : end);

    clearBuffer16(scaleXTable, SCREENBUFFERSIZE, start);

    int64_t val64 = (int64_t)(xOff - smX * (SINTABLEMAXVAL * 2 - start)) << (32 - SINTABLEPOWER);
    int64_t step64 = (int64_t)smX << (32 - SINTABLEPOWER);
    #pragma GCC unroll 32
    for (int16_t* ptr = scaleXTable + start; ptr < scaleXTable + end; ++ptr)
    {
        *ptr = val64 >> 32;
        val64 += step64;
    }

    clearBuffer16(scaleXTable + end, SCREENBUFFERSIZE, SCALETABLEENTRIES - end);

    start = (SINTABLEMAXVAL * 2) - yOff / smY;
    end = start + (SCREENHEIGHT << SINTABLEPOWER) / smY;
    if (yOff < 0) { start++; }
    start = start < 0 ? 0 : (start > SCALETABLEENTRIES ? SCALETABLEENTRIES : start);
    end = end < 0 ? 0 : (end > SCALETABLEENTRIES ? SCALETABLEENTRIES : end);

    clearBuffer16(scaleYTable, SCREENBUFFERSIZE, start);

    int64_t stepsPerBucket64 = (((int64_t)SINTABLEENTRIES)<<32) / smY;
    int32_t stepsPerBucketInt = stepsPerBucket64 >> 32;
    int32_t stepsPerBucketFrac = stepsPerBucket64 & 0xFFFFFFFF;
    int16_t* ptr = scaleYTable + start;
    int16_t* endPtr = scaleYTable + end;
    int16_t* safeEndPtr = endPtr - stepsPerBucketInt;
    int32_t val = (yOff - smY * (SINTABLEMAXVAL * 2 - start));
    int32_t lineOffset = (val >> SINTABLEPOWER) * SCREENWIDTH;
    int32_t bucketLeft = SINTABLEENTRIES - (val & (SINTABLEENTRIES-1));
    int64_t stepsLeft64 = (((int64_t)(bucketLeft + smY - 1))<<32) / smY;
    int32_t stepsLeftInt = stepsLeft64 >> 32;
    if (stepsLeftInt > end - start) stepsLeftInt = end - start;
    ptr = clearBuffer16(ptr, lineOffset, stepsLeftInt);

    int32_t writeCount = 0;
    int32_t fracTotal = stepsLeft64 & 0xFFFFFFFF;

    asm volatile (
        "cmpl %[safeEndPtr], %[ptr] \n"
        "jnb 3f \n"
        "1: \n"
        "addl %[screenwidth], %[lineOffset] \n"
        "addl %[stepsPerBucketFrac], %[fracTotal] \n"
        "adcl %[stepsPerBucketInt], %[writeCount] \n"
        "rep stosw \n" // After call writeCount is zero
        "cmpl %[safeEndPtr], %[ptr] \n"
        "jb 1b \n"
        "3: \n"

        : [ptr]"+D"(ptr), [lineOffset]"+a"(lineOffset), [writeCount]"+c"(writeCount), [fracTotal]"+r"(fracTotal)
        : [screenwidth]"i"(SCREENWIDTH), [safeEndPtr]"r"(safeEndPtr), [stepsPerBucketInt]"r"(stepsPerBucketInt), [stepsPerBucketFrac]"r"(stepsPerBucketFrac)
        : "memory", "cc"
    );

    if (ptr < endPtr)
    {
        lineOffset += SCREENWIDTH;
        ptr = clearBuffer16(ptr, lineOffset, endPtr - ptr);
    }

    clearBuffer16(scaleYTable + end, SCREENBUFFERSIZE, SCALETABLEENTRIES - end);
}

void setPalette()
{
    for (int i = 0; i < 16; ++i)
    {
        const int red = (i*63)/15;
        for (int j = 0; j < 16; ++j)
        {
            const int green = (j*63)/15;
            const int blue = (126-(red+green))>>1;
            setPaletteEntry(i*16+j, red, green, blue);
        }
    }
    setPaletteEntry(0, 0, 0, 0);
    setPaletteEntry(1, 0, 0, 0);
}

uint8_t keyState[128] = {0};
_go32_dpmi_seginfo oldKeyHandler, newKeyHandler;
uint8_t oldSpaceState;
uint8_t oldSlashState;

void keyHandler()
{
    uint8_t scanCode = inb(0x60);
    keyState[scanCode & 0x7F] = !(scanCode & 0x80);
    outb(0x20, 0x20); // send EOI to PIC
}

void installKeyHandler()
{
    _go32_dpmi_get_protected_mode_interrupt_vector(9, &oldKeyHandler);
    newKeyHandler.pm_offset = (uint32_t)keyHandler;
    newKeyHandler.pm_selector = _go32_my_cs();
    _go32_dpmi_allocate_iret_wrapper(&newKeyHandler);
    _go32_dpmi_set_protected_mode_interrupt_vector(9, &newKeyHandler);
}

void removeKeyHandler()
{
    _go32_dpmi_set_protected_mode_interrupt_vector(9, &oldKeyHandler);
    _go32_dpmi_free_iret_wrapper(&newKeyHandler);
}

void setMode(uint16_t mode)
{
    __asm__ volatile ("int $0x10" : "+a"(mode));
}

void printChar(char c)
{
    uint32_t ax = 0x0200;
    __asm__ volatile ("int $0x21" : "+a"(ax), "+d"(c));
}

void credits()
{
    const char* lines[] = {
        "",
        "Bubble Universe",
        "by Movie Vertigo",
        "youtube.com/movievertigo",
        "twitter.com/movievertigo",
        ""
    };

    for (int i = 0; i < sizeof(lines)/sizeof(lines[0]); ++i)
    {
        int padding = (80 - strlen(lines[i])) / 2;
        for (int j = 0; j < padding; ++j) { printChar(' '); }
        for (int j = 0; j < strlen(lines[i]); ++j) { printChar(lines[i][j]); }
        printChar('\r'); printChar('\n');
    }
}

void bubbleUniverse()
{
    int32_t scaleMulY = SCALEMUL<<8;
    int32_t scaleMulX = (scaleMulY*ASPECTMUL)>>8;
    int32_t animSpeed = INITANIMSPEED;
    int32_t oldAnimSpeed = 0;
    int32_t animTime = 0;
    int32_t xOffset = 0;
    int32_t yOffset = 0;
    uint8_t debug = 0;

    clearBuffer(backBuffer, 0, SCREENBUFFERSIZE/4);

    while (1)
    {
        if (debug) setPaletteEntry(0, 32, 32, 0);
        moveScreenBuffer();
        if (debug) setPaletteEntry(0, 0, 32, 32);

        int32_t ang1Start = animTime & (SINTABLEENTRIES - 1);
        int32_t ang2Start = animTime & (SINTABLEENTRIES - 1);

        int32_t smX = scaleMulX >> 8;
        int32_t smY = scaleMulY >> 8;
        int32_t xOff = (xOffset * smX) + ((SCREENWIDTH >> 1) << SINTABLEPOWER);
        int32_t yOff = (yOffset * smY) + ((SCREENHEIGHT >> 1) << SINTABLEPOWER);

        calcScaleTables(smX, smY, xOff, yOff);

        if (debug) setPaletteEntry(0, 0, 0, 63);

        for (int i = 0; i < CURVECOUNT; i += CURVESTEP)
        {
            uint32_t col = (i & 0xF0) - 1;
            uint32_t x = SINTABLEMAXVAL*4, y = SINTABLEMAXVAL*4, pos = 0;
            uint32_t* sinAng1Start = sinTable + ang1Start;
            uint32_t* sinAng2Start = sinTable + ang2Start;
            uint32_t j = ITERATIONS >> 4;

#define JLOOP(PIXA,PIXB) \
                "movl (%[sinAng2Start], %[y], 2), %[y] \n" \
                PIXA \
                "addl (%[sinAng1Start], %[x], 2), %[y] \n" \
                "movw %w[y], %w[x] \n" \
                "shrl $16, %[y] \n" \
                "movw %c[scaleXTable](%[x]), %w[pos] \n" \
                "addw %c[scaleYTable](%[y]), %w[pos] \n" \
                PIXB

#define DECJ    "decl %[j] \n"
#define PIX     "jc 2f \n" \
                "movb %b[col], %c[backBuffer](%[pos]) \n" \
                "2: \n"
#define INCCOL  "incl %[col] \n"

#define JLOOP1  JLOOP(INCCOL,"")
#define JLOOP2  JLOOP(PIX,"")
#define JLOOP3  JLOOP(PIX,DECJ PIX)

            asm volatile (
                "1: \n"

                JLOOP1 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP2 JLOOP3

                "jnz 1b \n"

                : [x]"+r"(x), [y]"+r"(y), [col]"+b"(col), [j]"+r"(j), [pos]"+r"(pos)
                : [sinAng1Start]"S"(sinAng1Start), [sinAng2Start]"D"(sinAng2Start),
                  [scaleXTable]"i"(scaleXTable), [scaleYTable]"i"(scaleYTable), [backBuffer]"i"(backBuffer)
                : "memory", "cc"
            );

            ang1Start = (ang1Start + ANG1INC) & (SINTABLEENTRIES - 1);
            ang2Start = (ang2Start + ANG2INC) & (SINTABLEENTRIES - 1);
        }

        animTime += animSpeed;

        if (keyState[KEY_ESCAPE]) break;
        if (keyState[KEY_HOME]) { scaleMulY = SCALEMUL<<8; scaleMulX = (scaleMulY*ASPECTMUL)>>8; animSpeed = INITANIMSPEED; xOffset = 0; yOffset = 0; }
        if (keyState[KEY_END]) { scaleMulY = SCALEMUL<<8; scaleMulX = (scaleMulY*ASPECTMUL)>>8; animSpeed = 0; animTime = 0; xOffset = 0; yOffset = 0; }
        if (keyState[KEY_MINUS]) animSpeed -= ANIMSPEEDCHANGE;
        if (keyState[KEY_EQUAL]) animSpeed += ANIMSPEEDCHANGE;
        if (keyState[KEY_RETURN]) { scaleMulY = (scaleMulY * SCALEINSPEED)>>8; scaleMulX = (scaleMulY*ASPECTMUL)>>8; }
        if (keyState[KEY_BACKSPACE]) { scaleMulY = (scaleMulY * SCALEOUTSPEED)>>8; scaleMulX = (scaleMulY*ASPECTMUL)>>8; }
        if (keyState[KEY_SPACE] && !oldSpaceState) { if (animSpeed == 0) { animSpeed = oldAnimSpeed; } else { oldAnimSpeed = animSpeed; animSpeed = 0; } }
        if (keyState[KEY_SLASH] && !oldSlashState) { debug = !debug; setPaletteEntry(0, 0, 0, 0); }
        if (keyState[KEY_LEFT]) xOffset += MOVESPEED/scaleMulY;
        if (keyState[KEY_RIGHT]) xOffset -= MOVESPEED/scaleMulY;
        if (keyState[KEY_UP]) yOffset += MOVESPEED/scaleMulY;
        if (keyState[KEY_DOWN]) yOffset -= MOVESPEED/scaleMulY;

        oldSpaceState = keyState[KEY_SPACE];
        oldSlashState = keyState[KEY_SLASH];

        if (debug) setPaletteEntry(0, 0, 0, 0);
        vsync();
    }
}

int main()
{
    __djgpp_nearptr_enable();
    installKeyHandler();

    // Set VGA Mode 13h (320x200 x 256)
    setMode(0x13);

    screenBuffer = (uint8_t*)(SCREENBUFFER + __djgpp_conventional_base);

    setPalette();
    expandSinTable();

    bubbleUniverse();
    // Restore text mode
    setMode(0x03);

    credits();

    removeKeyHandler();
    __djgpp_nearptr_disable();

    return 0;
}
