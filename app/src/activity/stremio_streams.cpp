/*
    Stremio stream picker -- implementation.

    A compact, scrollable, selectable list of streams. Uses the file-list row
    layout (small static icon + text, no thumbnails to load) so it scrolls fast.
*/
#include "activity/stremio_streams.hpp"
#include "activity/stremio_resume.hpp"
#include "view/recycling_grid.hpp"
#include "view/svg_image.hpp"
#include "view/mpv_core.hpp"
#include "tab/remote_view.hpp"
#include "api/stremio.hpp"

#include <algorithm>

using namespace brls::literals;

namespace {

// Fetches subtitles from the configured subtitles addon (SubSource etc.) for
// the title being played and attaches them to MPV once the file is loaded.
// They then appear in the player's + menu Subtitle picker alongside any
// embedded tracks.
class SubLoader {
public:
    static SubLoader& instance() {
        static SubLoader inst;
        return inst;
    }

    // Call right before starting playback of {type, id}.
    void prepare(const std::string& type, const std::string& id) {
        this->init();
        this->pending.clear();
        this->fileLoaded = false;
        if (stremio::SUBTITLES_ADDON.empty()) return;

        int ticket = ++this->requestTicket;
        std::string url = stremio::SUBTITLES_ADDON + "/subtitles/" + type + "/" + id + ".json";
        stremio::getJSON<stremio::SubtitleList>(
            [this, ticket](stremio::SubtitleList r) {
                if (ticket != this->requestTicket) return;  // a newer title started
                // Keep the first subtitle per language, capped, so the picker
                // stays usable (addons can return dozens per release).
                std::vector<std::string> seen;
                for (auto& s : r.subtitles) {
                    if (this->pending.size() >= 12) break;
                    if (std::find(seen.begin(), seen.end(), s.lang) != seen.end()) continue;
                    seen.push_back(s.lang);
                    this->pending.push_back(s);
                }
                if (this->fileLoaded) this->attach();
            },
            [](const std::string& e) { brls::Logger::warning("subtitles addon: {}", e); }, url);
    }

private:
    void init() {
        if (this->inited) return;
        this->inited = true;
        MPVCore::instance().getEvent()->subscribe([this](MpvEventEnum e) {
            switch (e) {
            case MpvEventEnum::MPV_LOADED:
                this->fileLoaded = true;
                this->attach();
                break;
            case MpvEventEnum::MPV_STOP:
            case MpvEventEnum::END_OF_FILE:
                this->fileLoaded = false;
                this->pending.clear();
                break;
            default:
                break;
            }
        });
    }

    void attach() {
        auto& mpv = MPVCore::instance();
        for (auto& s : this->pending) {
            std::string title = s.lang.empty() ? "External" : s.lang;
            // "auto" = add without selecting; the user picks via the + menu.
            mpv.command("sub-add", s.url.c_str(), "auto", title.c_str(), s.lang.c_str());
        }
        this->pending.clear();
    }

    bool inited = false;
    bool fileLoaded = false;
    int requestTicket = 0;
    std::vector<stremio::Subtitle> pending;
};

// Clean text row built in code: name on top, full description below.
class StreamCell : public RecyclingGridItem {
public:
    StreamCell() {
        this->setFocusable(true);
        this->setAxis(brls::Axis::COLUMN);
        this->setPadding(12, 20, 12, 20);
        this->setCornerRadius(6);

        this->name = new brls::Label();
        this->name->setFontSize(24);
        this->addView(this->name);

        this->detail = new brls::Label();
        this->detail->setFontSize(18);
        this->addView(this->detail);
    }

    void prepareForReuse() override {
        this->setHeight(brls::View::AUTO);
    }

    brls::Label* name = nullptr;
    brls::Label* detail = nullptr;
};

class StreamSource : public RecyclingGridDataSource {
public:
    StreamSource(const ResumeEntry& key, const std::vector<stremio::Stream>& s)
        : key(key), list(s) {}

    size_t getItemCount() override { return this->list.size(); }

    RecyclingGridItem* cellForRow(RecyclingView* recycler, size_t index) override {
        StreamCell* cell = dynamic_cast<StreamCell*>(recycler->dequeueReusableCell("Cell"));
        const auto& s = this->list.at(index);
        const auto& detail = s.description.empty() ? s.title : s.description;

        cell->name->setVisibility(s.name.empty() && !detail.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
        cell->name->setText(s.name.empty() && detail.empty() ? "Stream" : s.name);
        cell->detail->setVisibility(detail.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
        cell->detail->setText(detail);
        return cell;
    }

    void onItemSelected(brls::Box* recycler, size_t index) override {
        auto s = this->list.at(index);
        if (s.url.empty()) return;
        // Remember what we're playing so the tracker can resume/record by id.
        ResumeTracker::instance().setCurrent(this->key);
        // Ask the subtitles addon (if configured) for subs for this title.
        SubLoader::instance().prepare(this->key.streamType, this->key.streamId);
        // Show the media title (movie name / "Series · S1E5 · Episode") on the
        // player OSD, not the raw stream/source name.
        std::string title = this->key.name.empty() ? s.name : this->key.name;
        RemoteView::play(s.url, title);
    }

    void clearData() override { this->list.clear(); }

private:
    ResumeEntry key;
    std::vector<stremio::Stream> list;
};

}  // namespace

StreamPicker::StreamPicker(
    const std::string& title, const std::vector<stremio::Stream>& streams, const ResumeEntry& resumeKey) {
    brls::Logger::debug("StreamPicker: {} streams", streams.size());
    this->setAxis(brls::Axis::COLUMN);
    this->setDimensions(brls::Application::contentWidth, brls::Application::contentHeight);
    this->setBackgroundColor(brls::Application::getTheme()["brls/background"]);
    this->setPadding(20, 40, 20, 40);
    // Hold focus here (hidden highlight) while the list loads / when empty,
    // so the outline can't float over the covered detail screen.
    this->setFocusable(true);
    this->setHideHighlight(true);

    this->recycler = new RecyclingGrid();
    this->recycler->setGrow(1.0f);
    this->recycler->setScrollingIndicatorVisible(false);
    this->recycler->spanCount = 1;
    this->recycler->isFlowMode = true;
    this->recycler->limitFlowRowHeight = false;
    this->recycler->estimatedRowSpace = 10;
    this->recycler->registerCell("Cell", []() -> RecyclingGridItem* { return new StreamCell(); });
    this->addView(this->recycler);

    if (streams.empty()) {
        this->recycler->setEmpty("No streams found");
    } else {
        // Keep add-on notices in the list so they can be read with a controller.
        this->recycler->setDataSource(new StreamSource(resumeKey, streams));
    }
    // Defer focus until after the activity is on screen.
    brls::sync([this]() { brls::Application::giveFocus(this); });
    brls::sync([this]() { brls::Application::giveFocus(this->recycler); });

    this->registerAction("hints/back"_i18n, brls::BUTTON_B, [](brls::View*) {
        brls::Application::popActivity();
        return true;
    });
}
