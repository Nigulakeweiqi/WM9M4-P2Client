#pragma once
#define _USE_MATH_DEFINES
#include <fmod.hpp>
#include <fmod_errors.h>
#include <cmath>
#include <thread>
#include <chrono>
#include <iostream>
#include <conio.h>
#include <vector>
#pragma comment(lib, "fmod_vc.lib")

class Sound {
private:
    FMOD::System* sys = nullptr;
    FMOD::Sound* room = nullptr;
    FMOD::Sound* dm = nullptr;
    bool ok = false;
    std::string lastErr;
    bool Fail(const char* where, FMOD_RESULT r) {
        lastErr = std::string(where) + ": " + FMOD_ErrorString(r);
        ok = false;
        return false;
    }
public:
    bool Init(const char* roomSoundPath, const char* dmSoundPath) {
        FMOD_RESULT r = FMOD::System_Create(&sys);
        if (r != FMOD_OK) return Fail("System_Create", r);

        r = sys->init(512, FMOD_INIT_NORMAL, nullptr);
        if (r != FMOD_OK) return Fail("init", r);

        r = sys->createSound(roomSoundPath, FMOD_DEFAULT, nullptr, &room);
        if (r != FMOD_OK) return Fail("createRoomSound", r);

        r = sys->createSound(dmSoundPath, FMOD_DEFAULT, nullptr, &dm);
        if (r != FMOD_OK) return Fail("createDMSound", r);

        ok = true;
        return true;
    }

    void Update() { if (sys) sys->update(); }

    void playRoomSound() {
        if (!ok || !sys || !room) return;
        sys->playSound(room, nullptr, false, nullptr);
    }
    void playDMSound() {
        if (!ok || !sys || !dm) return;
        sys->playSound(dm, nullptr, false, nullptr);
    }

    void Shutdown() {
        ok = false;
        if (room) { room->release(); room = nullptr; }
        if (dm) { dm->release();   dm = nullptr; }
        if (sys) { sys->close(); sys->release(); sys = nullptr; }
    }

    const std::string& LastError() const { return lastErr; }
};
