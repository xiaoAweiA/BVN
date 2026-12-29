#pragma once
#include "flash/flash_api.hpp"

namespace bvn {

struct StageKey;
struct TrainingSetup {
    std::string p1 = "ichigo", p2 = "naruto", assist1 = "kon", assist2 = "gaara", map = "Forest";
};

// Adapter for the compiled obvn release. The PC AIR shell uses a different API.
class ObvnGame {
public:
    explicit ObvnGame(FlashApi& api, int battleFps = 60) : api_(api), battleFps_(battleFps) {}
    ~ObvnGame();
    void settingsPath(const std::string& path) { settingsPath_=path; }
    bool settingsLoaded() const;
    bool boot(std::string& error);
    bool bootDesktop(std::string& error);
    bool desktop() const { return desktop_; }
    bool atMenu() const;
    bool ready() const;
    void showDiagnostics(bool enable);
    bool openMenu(std::string& error);
    bool startTraining(std::string& error, const TrainingSetup& setup = {});
    uint64_t scene() const;
    uint64_t document() const { return document_; }
    void key(int code, bool down);
    void key(const StageKey& event);
    struct CatalogStatus {
        bool assists=false;
        size_t page=0,count=0,total=0;
        unsigned order=0;
    };
    CatalogStatus catalogStatus() const;
    bool turnCatalog(int direction);
    bool sortCatalog();
    bool catalogPointer(size_t slot,bool click);
private:
    friend struct ObvnDisplayLifetime;
    bool bindSettings(std::string& error);
    bool changeCatalog(int direction,bool reorder);
    uint64_t lastCatalogGrid_=0;
    size_t catalogIndex_=0;
    unsigned catalogOrder_=0;
    std::string settingsPath_;
    uint64_t manager_ = 0;
    FlashApi& api_;
    bool desktop_=false;
    int battleFps_;
    uint64_t document_ = 0;
};

} // namespace bvn
