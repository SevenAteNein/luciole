#include "operations/metadata_cleaner.h"

#include "fs/cancel_token.h"
#include "fs/gio_interop.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <gio/gio.h>
#include <optional>
#include <utility>

namespace {
  using luciole::GioPtr;

  constexpr int kNameAttempts = 100;

  struct ToolRun {
    bool ok = false;
    // Exit status, or -1 when the tool did not exit normally.
    int status = -1;
    // The tool's last non-empty stderr line, for the failure message.
    std::string error;
  };

  bool hasTool(const char* name) {
    luciole::GString found(g_find_program_in_path(name));
    return found != nullptr;
  }

  ToolRun runTool(const std::vector<std::string>& arguments, GCancellable* cancellable) {
    std::vector<const char*> raw;
    raw.reserve(arguments.size() + 1);
    for (const auto& argument : arguments) {
      raw.push_back(argument.c_str());
    }
    raw.push_back(nullptr);
    GError* error = nullptr;
    const GioPtr<GSubprocess> process(g_subprocess_newv(
        raw.data(), static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE),
        &error
    ));
    if (!process) {
      ToolRun run{.ok = false, .error = error ? error->message : arguments.front()};
      g_clear_error(&error);
      return run;
    }
    char* errText = nullptr;
    if (!g_subprocess_communicate_utf8(process.get(), nullptr, cancellable, nullptr, &errText, &error)) {
      ToolRun run{.ok = false, .error = error ? error->message : arguments.front()};
      g_clear_error(&error);
      g_free(errText);
      g_subprocess_force_exit(process.get());
      (void)g_subprocess_wait(process.get(), nullptr, nullptr);
      return run;
    }
    ToolRun run{
        .ok = g_subprocess_get_successful(process.get()) != FALSE,
        .status = g_subprocess_get_if_exited(process.get()) ? g_subprocess_get_exit_status(process.get()) : -1,
        .error = {}
    };
    if (!run.ok) {
      const std::string_view text = errText != nullptr ? errText : "";
      std::size_t end = text.size();
      while (end > 0) {
        const auto start = text.rfind('\n', end - 1);
        const auto begin = start == std::string_view::npos ? 0 : start + 1;
        const auto line = text.substr(begin, end - begin);
        if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
          run.error = std::string(line);
          break;
        }
        end = begin == 0 ? 0 : begin - 1;
      }
      if (run.error.empty()) {
        run.error = i18n::tr("actions.metadata.tool-failed", "tool", arguments.front());
      }
    }
    g_free(errText);
    return run;
  }

  // Copies `source` to `destination`; `replace` overwrites, otherwise an existing destination fails with EXISTS.
  bool copyFile(const std::string& source, const std::string& destination, bool replace, GError** error) {
    const GioPtr<GFile> from(g_file_new_for_path(source.c_str()));
    const GioPtr<GFile> to(g_file_new_for_path(destination.c_str()));
    return g_file_copy(
        from.get(), to.get(), replace ? G_FILE_COPY_OVERWRITE : G_FILE_COPY_NONE, nullptr, nullptr, nullptr, error
    );
  }

  void removeFile(const std::string& path) {
    const GioPtr<GFile> file(g_file_new_for_path(path.c_str()));
    (void)g_file_delete(file.get(), nullptr, nullptr);
  }

  std::string mimeType(const luciole::MetadataCleanItem& item) {
    if (!item.contentType.empty() && item.contentType != "application/octet-stream") {
      return item.contentType;
    }
    gboolean uncertain = FALSE;
    luciole::GString guessed(g_content_type_guess(item.path.c_str(), nullptr, 0, &uncertain));
    if (!guessed) {
      return {};
    }
    luciole::GString mime(g_content_type_get_mime_type(guessed.get()));
    return mime ? std::string(mime.get()) : std::string{};
  }

  // Where ffmpeg writes before the result replaces the reserved copy: same folder and extension, so ffmpeg picks the
  // same container.
  std::string scratchPath(const std::string& output) {
    luciole::GString folder(g_path_get_dirname(output.c_str()));
    luciole::GString name(g_path_get_basename(output.c_str()));
    luciole::GString path(g_build_filename(folder.get(), (std::string(".luciole-clean-") + name.get()).c_str(), nullptr));
    return path.get();
  }

  bool replaceWith(const std::string& scratch, const std::string& output) {
    const GioPtr<GFile> from(g_file_new_for_path(scratch.c_str()));
    const GioPtr<GFile> to(g_file_new_for_path(output.c_str()));
    return g_file_move(from.get(), to.get(), G_FILE_COPY_OVERWRITE, nullptr, nullptr, nullptr, nullptr);
  }

  enum class Outcome : std::uint8_t { Cleaned, Unsupported, Failed };

  // Cleans the reserved copy `output` of `item.path`. On failure `output` may hold anything; the caller deletes it.
  Outcome clean(const luciole::MetadataCleanItem& item, const std::string& output, GCancellable* cancellable,
                std::string& reason) {
    const auto mime = mimeType(item);
    const bool pdf = mime == "application/pdf";
    const bool image = mime.starts_with("image/");
    const bool media = mime.starts_with("audio/") || mime.starts_with("video/");
    const bool mat2 = hasTool("mat2");
    bool tried = false;
    // Puts the original back into the copy before the next tool, so a half-done run never leaks into it.
    const auto restore = [&] {
      GError* error = nullptr;
      const bool ok = copyFile(item.path, output, true, &error);
      if (!ok && error != nullptr) {
        reason = error->message;
      }
      g_clear_error(&error);
      return ok;
    };
    const auto attempt = [&](const std::vector<std::string>& arguments) {
      if (tried && !restore()) {
        return false;
      }
      tried = true;
      const auto run = runTool(arguments, cancellable);
      if (!run.ok) {
        reason = run.error;
      }
      return run.ok;
    };

    if (pdf) {
      if (hasTool("exiftool") && hasTool("qpdf")) {
        // exiftool only appends a revision; qpdf's rewrite drops the old one, so the metadata cannot be recovered.
        if (attempt({"exiftool", "-q", "-all:all=", "-overwrite_original", "--", output})) {
          const auto run = runTool({"qpdf", "--linearize", "--replace-input", "--", output}, cancellable);
          // qpdf exits 3 when it wrote the file but had warnings.
          if (run.ok || run.status == 3) {
            return Outcome::Cleaned;
          }
          reason = run.error;
        }
      }
      if (mat2 && attempt({"mat2", "--inplace", "--lightweight", "--", output})) {
        return Outcome::Cleaned;
      }
      return tried ? Outcome::Failed : Outcome::Unsupported;
    }

    if (mat2) {
      if (attempt({"mat2", "--inplace", "--", output})) {
        return Outcome::Cleaned;
      }
    }
    if (image) {
      if (hasTool("exiftool") && attempt({"exiftool", "-q", "-all=", "-overwrite_original", "--", output})) {
        return Outcome::Cleaned;
      }
      if (hasTool("exiv2") && attempt({"exiv2", "-q", "rm", output})) {
        return Outcome::Cleaned;
      }
      return tried ? Outcome::Failed : Outcome::Unsupported;
    }
    if (media && hasTool("ffmpeg")) {
      const auto scratch = scratchPath(output);
      const std::array<std::vector<std::string>, 2> variants{{
          // Every stream, without global, stream or chapter metadata.
          {"ffmpeg", "-nostdin", "-v", "error", "-y", "-i", item.path, "-map", "0", "-map_metadata", "-1",
           "-map_metadata:s", "-1", "-map_chapters", "-1", "-c", "copy", "-fflags", "+bitexact", "-flags:v",
           "+bitexact", "-flags:a", "+bitexact", scratch},
          // Containers that refuse some of the source's streams: ffmpeg's default stream choice.
          {"ffmpeg", "-nostdin", "-v", "error", "-y", "-i", item.path, "-map_metadata", "-1", "-map_chapters", "-1",
           "-c", "copy", "-fflags", "+bitexact", scratch},
      }};
      for (const auto& arguments : variants) {
        const auto run = runTool(arguments, cancellable);
        if (run.ok && replaceWith(scratch, output)) {
          return Outcome::Cleaned;
        }
        reason = run.ok ? i18n::tr("actions.metadata.write-failed") : run.error;
        removeFile(scratch);
      }
      return Outcome::Failed;
    }
    if (tried && !reason.contains("not supported") && !reason.contains("unsupported")) {
      return Outcome::Failed;
    }
    return Outcome::Unsupported;
  }

  std::string displayName(const std::string& path) {
    luciole::GString name(g_filename_display_basename(path.c_str()));
    return name ? std::string(name.get()) : path;
  }
} // namespace

std::string luciole::metadataCleanName(std::string_view basename, int attempt) {
  std::size_t dot = basename.rfind('.');
  if (dot == 0 || dot == std::string_view::npos) {
    dot = basename.size();
  } else if (const auto tar = basename.rfind(".tar.", dot); tar != std::string_view::npos && tar > 0 && tar + 4 == dot) {
    dot = tar;
  }
  std::string name(basename.substr(0, dot));
  name += "_CLEAN";
  if (attempt > 1) {
    name += '-';
    name += std::to_string(attempt);
  }
  name += basename.substr(dot);
  return name;
}

struct luciole::MetadataCleaner::State {
  CancelToken token;
  std::atomic<bool> busy = false;
  bool active = true;
};

luciole::MetadataCleaner::MetadataCleaner() : m_state(std::make_shared<State>()) {}

luciole::MetadataCleaner::~MetadataCleaner() {
  m_state->active = false;
  m_state->token.cancel();
}

bool luciole::MetadataCleaner::busy() const { return m_state->busy; }

void luciole::MetadataCleaner::start(
    std::vector<MetadataCleanItem> items, std::function<void(MetadataCleanResult)> completed
) {
  struct Request {
    std::shared_ptr<State> state;
    std::vector<MetadataCleanItem> items;
    std::function<void(MetadataCleanResult)> completed;
    MetadataCleanResult result;
  };
  m_state->busy = true;
  GTask* task = g_task_new(
      nullptr, gioCancellable(m_state->token),
      [](GObject*, GAsyncResult* result, gpointer) {
        auto& request = *static_cast<Request*>(g_task_get_task_data(G_TASK(result)));
        (void)g_task_propagate_boolean(G_TASK(result), nullptr);
        request.state->busy = false;
        if (request.state->active) {
          request.completed(std::move(request.result));
        }
      },
      nullptr
  );
  g_task_set_task_data(
      task, new Request{m_state, std::move(items), std::move(completed), {}},
      [](gpointer data) { delete static_cast<Request*>(data); }
  );
  g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
    auto& request = *static_cast<Request*>(data);
    for (const auto& item : request.items) {
      const auto name = displayName(item.path);
      if (g_cancellable_is_cancelled(cancellable)) {
        request.result.failed.push_back({name, i18n::tr("actions.metadata.cancelled")});
        continue;
      }
      luciole::GString folder(g_path_get_dirname(item.path.c_str()));
      luciole::GString base(g_path_get_basename(item.path.c_str()));
      // Reserve the copy's name: copying without overwrite fails on an existing file, so try the next name.
      std::optional<std::string> output;
      std::string reason;
      for (int attempt = 1; attempt <= kNameAttempts && !output; ++attempt) {
        luciole::GString path(g_build_filename(folder.get(), metadataCleanName(base.get(), attempt).c_str(), nullptr));
        GError* error = nullptr;
        if (copyFile(item.path, path.get(), false, &error)) {
          output = path.get();
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
          reason = error != nullptr ? error->message : std::string{};
          g_clear_error(&error);
          break;
        }
        g_clear_error(&error);
      }
      if (!output) {
        request.result.failed.push_back(
            {name, reason.empty() ? i18n::tr("actions.metadata.no-free-name") : std::move(reason)}
        );
        continue;
      }
      switch (clean(item, *output, cancellable, reason)) {
      case Outcome::Cleaned:
        request.result.cleaned.push_back(*output);
        break;
      case Outcome::Unsupported:
        removeFile(*output);
        request.result.unsupported.push_back(name);
        break;
      case Outcome::Failed:
        removeFile(*output);
        request.result.failed.push_back({name, std::move(reason)});
        break;
      }
    }
    g_task_return_boolean(task, TRUE);
  });
  g_object_unref(task);
}
