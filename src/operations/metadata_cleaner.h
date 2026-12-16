#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  // One file to clean: its native path and the MIME type the listing knew, empty when unknown.
  struct MetadataCleanItem {
    std::string path;
    std::string contentType;
  };
  struct MetadataCleanFailure {
    std::string name;
    std::string reason;
  };
  struct MetadataCleanResult {
    // Native paths of the cleaned copies written.
    std::vector<std::string> cleaned;
    // Names of files no tool can clean.
    std::vector<std::string> unsupported;
    std::vector<MetadataCleanFailure> failed;
  };

  // The cleaned copy's name for `basename`: "photo.jpg" -> "photo_CLEAN.jpg", "notes" -> "notes_CLEAN",
  // ".hidden" -> ".hidden_CLEAN", "a.tar.gz" -> "a_CLEAN.tar.gz". `attempt` > 1 adds "-<attempt>" after "_CLEAN" so an
  // existing file is never replaced.
  std::string metadataCleanName(std::string_view basename, int attempt = 1);

  // Writes a copy of each file without its metadata, beside the original, which stays as it is. Per file it tries
  // mat2 first; images mat2 cannot handle (raw, HEIC) go to exiftool and then exiv2; audio and video to ffmpeg. PDFs
  // go to exiftool followed by a qpdf rewrite, which keeps their text (mat2 would turn each page into an image), and
  // to mat2's lightweight mode if that fails. The tools are found on PATH.
  class MetadataCleaner {
  public:
    MetadataCleaner();
    ~MetadataCleaner();
    MetadataCleaner(const MetadataCleaner&) = delete;
    MetadataCleaner& operator=(const MetadataCleaner&) = delete;
    bool busy() const;
    // Cleans `items` in order on a worker thread; `completed` runs on the main loop unless the cleaner was destroyed.
    void start(std::vector<MetadataCleanItem> items, std::function<void(MetadataCleanResult)> completed);

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
