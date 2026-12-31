#include "ACSRAM.h"
#include <cstdlib>
#include <cstring>
#include "IopMem.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/StringUtil.h"
#include "ps2/BiosTools.h"
#include "ACMACROS.h"

u8 ACSRAM::buffer[ACSRAM_MAX_SIZE];
u8 compbuf[ACSRAM_MAX_SIZE] = {0};
std::string ACSRAM::filepath = "";
bool LockSave = false; //why? because I dont wanna wipe an SRAM image that already existed but failed to be read


// TC mods (NF): Time Crisis 3 keeps a five-point gun calibration (centre and four corners) in its
// saved settings, twice (a working copy and a spare 400 bytes later). This emulator reports the gun
// on the game's own 640x448 scale, for which the game's standard values are exactly right; they are
// the values the two-player copies have always used. A settings file carried over from the older
// emulator holds values shot by hand on that emulator's 640x224 scale, which put the aim far off
// here. Put the standard values in place whenever the file holds anything else, so the aim is the
// same on every setup. TC_TC3_GUN_CAL=game keeps whatever the file holds.
static void TcFixTc3GunCalibration()
{
    static const u8 id[8] = {'T', 'S', 'T', '-', '0', '3', 'A', ' '};
    static const s16 standard[10] = {320, 220, 90, 360, 550, 360, 550, 80, 90, 80};
    constexpr u32 at = 216, spare = 616;
    if (std::memcmp(ACSRAM::buffer + 4, id, sizeof(id)) != 0)
        return; // not Time Crisis 3's settings
    const char* keep = std::getenv("TC_TC3_GUN_CAL");
    if (keep && (keep[0] == 'g' || keep[0] == 'G'))
        return;
    s16 now[10];
    std::memcpy(now, ACSRAM::buffer + at, sizeof(now));
    if (std::memcmp(now, standard, sizeof(standard)) == 0)
        return;
    // only replace something that looks like a calibration: five points inside a 640x448 field
    for (u32 i = 0; i < 10; i += 2)
        if (now[i] < 0 || now[i] > 640 || now[i + 1] < 0 || now[i + 1] > 448)
            return;
    // The game checks the settings with a total: the 32-bit number at byte 400 is the sum of bytes
    // 0 to 399. If that total is wrong the game throws every setting away (free play included), so
    // only touch a file whose total is right, and write the new total with the change.
    const auto total = []() {
        u32 t = 0;
        for (u32 i = 0; i < 400; i++)
            t += ACSRAM::buffer[i];
        return t;
    };
    u32 saved_total;
    std::memcpy(&saved_total, ACSRAM::buffer + 400, 4);
    if (saved_total != total())
    {
        Console.Warning("[TC3 Gun] Saved settings total does not match; gun calibration left alone.");
        return;
    }
    const bool spare_same = std::memcmp(ACSRAM::buffer + spare, now, sizeof(now)) == 0;
    std::memcpy(ACSRAM::buffer + at, standard, sizeof(standard));
    if (spare_same)
        std::memcpy(ACSRAM::buffer + spare, standard, sizeof(standard));
    const u32 new_total = total();
    std::memcpy(ACSRAM::buffer + 400, &new_total, 4);
    Console.WriteLn(Color_StrongGreen, "[TC3 Gun] Standard gun calibration put in place of the saved one (was centre %d,%d corners %d,%d %d,%d %d,%d %d,%d; spare copy %s).",
        now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8], now[9], spare_same ? "updated too" : "left alone");
}

int ACSRAM::ReadFile() {
    Error error;
    FILE* FD = std::fopen(ACSRAM::filepath.c_str(), "r+b");
    if (FD) {
        // unlike PS2 NVRAM, which we can do a generic damage/invalid detection attempt. 
        // ACSRAM is per-game, and not all of them strongly check if it has valid data
        // this is even problematic on real hardware, where such games can behave erratically when ran on a machine whose ACSRAM has payload of another game
        if (std::fread(compbuf, sizeof(compbuf), 1, FD) == 1) {
            std::memcpy(ACSRAM::buffer, compbuf, ACSRAM_MAX_SIZE);
            Console.WriteLn(Color_StrongCyan, "%-16s OK", __FUNCTION__);
            TcFixTc3GunCalibration();
            return 1;
        } else {
            Console.ErrorFmt("ACSRAM: Could not read all the data. locking save");
            LockSave = true; // file opened but failed to read? forbid from saving 
        }
	    std::fclose(FD);
    } else {
        Console.ErrorFmt("ACSRAM: Could not open input image file {} '{}'", errno, strerror(errno));
    }
    Console.Warning("ACSRAM: failed to read SRAM. Preparing blank buffer");
    ACSRAM::Clear(0x0);
    LockSave = false;
    return 0;
}

int ACSRAM::WriteFile() {
    if (LockSave) {
        Console.Warning("ACSRAM: skipping sram save to preserve existing image");
        return 0;
    }
	Error error;
    FILE* FD = std::fopen(ACSRAM::filepath.c_str(), "r+b");
    if (!FD) {
        FD = std::fopen(ACSRAM::filepath.c_str(), "w+b"); 
        if (!FD) {
            Console.ErrorFmt("ACSRAM: Could not open output image file {} '{}'", errno, strerror(errno));
            return errno;
        }
    }

	if (std::fread(compbuf, sizeof(compbuf), 1, FD) == 1 &&
		(std::memcmp(compbuf, ACSRAM::buffer, ACSRAM_MAX_SIZE) == 0)) {
		DEV_LOG("ACSRAM has not changed, skip writing to disk.");
	    std::fclose(FD);
		return 0;
	}

	if (FileSystem::FSeek64(FD, 0, SEEK_SET) == 0 &&
		std::fwrite(ACSRAM::buffer, ACSRAM_MAX_SIZE, 1, FD) == 1) {
		INFO_LOG("ACSRAM saved to {}.", Path::GetFileName(ACSRAM::filepath));
		Console.WriteLn(Color_StrongGreen, "ACSRAM: saved settings written to disk.");
	}
	else
	{
	    std::fclose(FD);
		ERROR_LOG("Failed to save ACSRAM to {}: {}", Path::GetFileName(ACSRAM::filepath), strerror(errno));
        return EIO;
    }
	std::fclose(FD);
    return 0;
}

#define OOB_REPORT(T) Console.Error("%s: out of bound index: %08X", __FUNCTION__, T);
#define GET_SRAM_OFF(t) ((t - ACSRAM_ADDR_BASE)/2) // u8 buffer on u16 MMIO, halve the address to get real offset

void ACSRAM::Clear(u8 fillerbyte) {
    std::memset(ACSRAM::buffer, fillerbyte, sizeof(ACSRAM::buffer));
}

u8 ACSRAM::Read8(u32 addr) {
    u32 T = GET_SRAM_OFF(addr);
    if (T < ACSRAM_MAX_SIZE) {
        ACSRAM_LOG("read8  [%04X]:%02X", T, ACSRAM::buffer[T]);
        return ACSRAM::buffer[T];
    } else OOB_REPORT(T);
    return 0;
}

u16 ACSRAM::Read16(u32 addr) {
    u32 T = GET_SRAM_OFF(addr);
    if (T < ACSRAM_MAX_SIZE) {
        ACSRAM_LOG("read16 [%04X]:%02X", T, ACSRAM::buffer[T]);
        return ACSRAM::buffer[T];
    } else OOB_REPORT(T);
    return 0;
}

static u32 s_dirty_frames = 0;

void ACSRAM::Write16(u32 addr, u16 val) {
    u32 T = GET_SRAM_OFF(addr);
    if (T < ACSRAM_MAX_SIZE) {
        ACSRAM_LOG("write16 [%04X]=%02X", T, val);
        if (ACSRAM::buffer[T] != static_cast<u8>(val))
            s_dirty_frames = 1; // TC mods (NF): changed, save soon
        ACSRAM::buffer[T] = val;
    } else OOB_REPORT(T);
}

// TC mods (NF): the settings memory is 8 bits wide on a 16-bit bus, so each cell is the low byte of
// a 16-bit address. Games mostly write it 16 bits at a time, but a byte write to the low byte is the
// same thing and used to be thrown away, which lost anything a game saved that way (test menu
// choices did not survive a restart). Kept for every game in single player, and for Cobra in two
// player as well (its card reader setting). The other two-player (link) copies, which have had long
// testing, behave exactly as before: there the writes are only counted.
void ACSRAM::Write8(u32 addr, u8 val) {
    static u32 seen = 0;
    static int keep = -1;
    if (keep < 0) {
        const char* role = std::getenv("TC_LINK_ROLE");
        // Cobra's two-player copies keep them too: its card reader is switched on in its test menu
        const bool cobra = ACSRAM::filepath.find("cobra") != std::string::npos;
        keep = (role && role[0] && !cobra) ? 0 : 1;
    }
    if (seen++ == 0)
        Console.WriteLn(Color_StrongGreen, "ACSRAM: the game writes its saved settings a byte at a time (%s).", keep ? "kept" : "counted only in the two-player copies");
    if (!keep || (addr & 1))
        return;
    ACSRAM::Write16(addr, val);
}

// TC mods (NF): save the SRAM about a second after the game last changed it, so test menu
// settings (free play, coins, calibration) survive even if the emulator is force-closed.
void ACSRAM::AutoSaveTick() {
    if (s_dirty_frames == 0)
        return;
    if (++s_dirty_frames > 60) {
        s_dirty_frames = 0;
        ACSRAM::WriteFile();
    }
}
