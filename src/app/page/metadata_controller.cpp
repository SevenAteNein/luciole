#include "app/page/metadata_controller.h"

#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/dialogs/dialog_chrome.h"
#include "wayland/popup_surface.h"

#include <cstddef>
#include <string>
#include <utility>

namespace {
  // Names shown in the status bar before the list ends in "…".
  constexpr std::size_t kListedNames = 3;

  std::string quoted(const std::string& name) { return "“" + name + "”"; }

  std::string nameList(const std::vector<std::string>& names) {
    std::string text;
    for (std::size_t index = 0; index < names.size() && index < kListedNames; ++index) {
      if (!text.empty()) {
        text += ", ";
      }
      text += quoted(names[index]);
    }
    if (names.size() > kListedNames) {
      text += ", …";
    }
    return text;
  }
} // namespace

MetadataController::MetadataController(PageContext& page) : m_page(page) {}

void MetadataController::open(const std::vector<luciole::DirectoryEntry>& targets) {
  if (m_cleaner.busy()) {
    m_page.actionError(i18n::tr("actions.metadata.busy"));
    return;
  }
  std::vector<luciole::MetadataCleanItem> items;
  items.reserve(targets.size());
  for (const auto& target : targets) {
    if (const auto path = target.location().nativePath()) {
      items.push_back({.path = *path, .contentType = std::string(target.contentType.value_or(""))});
    }
  }
  if (items.empty()) {
    m_page.actionError(i18n::tr("actions.metadata.needs-files"));
    return;
  }
  std::optional<luciole::Location> folder = targets.front().location().parent();
  std::string title;
  std::string hint;
  if (items.size() == 1) {
    const auto name = targets.front().location().basename().value_or("");
    title = i18n::tr("actions.metadata.confirm-title-named", "name", name);
    hint = i18n::tr("actions.metadata.confirm-hint-one", "copy", luciole::metadataCleanName(name));
  } else {
    title = i18n::trp("actions.metadata.confirm-title-items", static_cast<long>(items.size()));
    hint = i18n::tr("actions.metadata.confirm-hint-many");
  }

  m_page.cancelDrag();
  const float width = m_page.dialogWidth(DialogWidth::Small);
  const std::weak_ptr<int> lifetime = m_lifetime;
  auto root = ui::column(
      {.align = FlexAlign::Stretch},
      luciole::dialogHeader(title, "eraser", [this] { m_page.dismissPopup(); }),
      ui::label({.text = hint, .maxWidth = width - 24.0F, .maxLines = 6}),
      ui::row(
          {.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
          ui::button(
              {.text = i18n::tr("common.cancel"),
               .variant = ButtonVariant::Default,
               .onClick = [this] { m_page.dismissPopup(); }}
          ),
          ui::button(
              {.text = i18n::tr("actions.metadata.confirm-action"),
               .variant = ButtonVariant::Primary,
               .onClick =
                   [this, lifetime, items = std::move(items), folder = std::move(folder)]() mutable {
                     if (lifetime.expired()) {
                       return;
                     }
                     m_page.dismissPopup();
                     start(std::move(items), std::move(folder));
                   }}
          )
      )
  );
  luciole::applyDialogStyle(*root);
  m_page.showDialog(std::move(root), DialogWidth::Small);
  if (m_page.popupSurface() != nullptr) {
    m_page.activePopup().bind(ActivePopup::Kind::DeleteMetadata, [] {});
  }
}

void MetadataController::start(std::vector<luciole::MetadataCleanItem> items, std::optional<luciole::Location> folder) {
  if (items.empty() || m_cleaner.busy()) {
    return;
  }
  m_page.actionError(i18n::trp("actions.metadata.running", static_cast<long>(items.size())));
  m_cleaner.start(std::move(items), [this, folder = std::move(folder)](luciole::MetadataCleanResult result) {
    finished(result, folder);
  });
}

void MetadataController::finished(
    const luciole::MetadataCleanResult& result, const std::optional<luciole::Location>& folder
) {
  std::string message;
  const auto append = [&message](std::string part) {
    if (!message.empty()) {
      message += ' ';
    }
    message += std::move(part);
  };
  if (result.cleaned.size() == 1 && result.unsupported.empty() && result.failed.empty()) {
    const auto copy = luciole::Location::fromPath(result.cleaned.front()).basename().value_or("");
    append(i18n::tr("actions.metadata.done-named", "name", copy));
  } else if (!result.cleaned.empty()) {
    append(i18n::trp("actions.metadata.done", static_cast<long>(result.cleaned.size())));
  }
  if (!result.unsupported.empty()) {
    append(i18n::trp(
        "actions.metadata.unsupported", static_cast<long>(result.unsupported.size()), "names",
        nameList(result.unsupported)
    ));
  }
  if (result.failed.size() == 1) {
    const auto& failure = result.failed.front();
    append(i18n::tr("actions.metadata.failed-named", "name", failure.name, "reason", failure.reason));
  } else if (!result.failed.empty()) {
    std::vector<std::string> names;
    names.reserve(result.failed.size());
    for (const auto& failure : result.failed) {
      names.push_back(failure.name);
    }
    append(i18n::trp("actions.metadata.failed", static_cast<long>(result.failed.size()), "names", nameList(names)));
  }
  m_page.actionError(std::move(message));

  if (result.cleaned.empty() || !folder) {
    return;
  }
  auto& browser = m_page.browser();
  if (browser.model().snapshot().location == folder) {
    std::vector<luciole::Location> reveal;
    reveal.reserve(result.cleaned.size());
    for (const auto& path : result.cleaned) {
      reveal.push_back(luciole::Location::fromPath(path));
    }
    m_page.revealOnReload(std::move(reveal));
    browser.refresh();
  }
}
