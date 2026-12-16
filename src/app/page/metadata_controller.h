#pragma once

#include "fs/directory_entries.h"
#include "operations/metadata_cleaner.h"

#include <memory>
#include <optional>
#include <vector>

class PageContext;

// Delete Metadata: confirms, writes a cleaned copy of each selected file beside it, and reports the result in the
// status bar.
class MetadataController {
public:
  explicit MetadataController(PageContext& page);

  // Asks the user to confirm, then cleans `targets`.
  void open(const std::vector<luciole::DirectoryEntry>& targets);
  bool busy() const { return m_cleaner.busy(); }

private:
  void start(std::vector<luciole::MetadataCleanItem> items, std::optional<luciole::Location> folder);
  void finished(const luciole::MetadataCleanResult& result, const std::optional<luciole::Location>& folder);

  PageContext& m_page;
  luciole::MetadataCleaner m_cleaner;
  // Expires with this controller, so a dialog button pressed later does nothing.
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
};
