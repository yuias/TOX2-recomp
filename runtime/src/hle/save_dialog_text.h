// UI strings of the save data dialogs and the formatting of the texts built from save data. Source files
// are UTF-8, and the strings are plain data, so they live in this one header.

#pragma once

#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>

namespace tox2 {

// The strings in one language. The console shows these dialogs in the system language.
struct SaveDialogText {
    std::string_view heading_save;
    std::string_view heading_load;
    std::string_view heading_delete;  // reserved for Delete2
    std::string_view legend_enter;
    std::string_view legend_back;
    std::string_view new_data_title;
    std::string_view new_data_line;
    std::string_view empty_list;
    std::string_view confirm_save_new;
    std::string_view confirm_load_new;  // deliberately not RPCS3's "save this data?", which it also shows here
    std::string_view confirm_overwrite;
    std::string_view confirm_load;
    std::string_view confirm_delete;  // reserved for Delete2
    std::string_view error_no_space;
    std::string_view error_need_space_label;  // followed by "N KB"
    std::string_view error_failure;
    std::string_view error_broken;
    std::string_view error_no_data;
    std::string_view button_yes;
    std::string_view button_no;
};

inline constexpr SaveDialogText kSaveDialogTextJapanese = {
        .heading_save = "セーブ",
        .heading_load = "ロード",
        .heading_delete = "削除",
        .legend_enter = "決定",
        .legend_back = "戻る",
        .new_data_title = "新しいデータ",
        .new_data_line = "新しいデータを作成します",
        .empty_list = "セーブデータがありません",
        .confirm_save_new = "新しいデータにセーブしますか？",
        .confirm_load_new = "新しいデータを作成しますか？",
        .confirm_overwrite = "このデータに上書きしますか？",
        .confirm_load = "このデータをロードしますか？",
        .confirm_delete = "このデータを削除しますか？",
        .error_no_space = "空き容量が足りません。",
        .error_need_space_label = "必要な空き容量：",
        .error_failure = "セーブまたはロードに失敗しました。",
        .error_broken = "セーブデータが壊れています。",
        .error_no_data = "セーブデータが見つかりません。",
        .button_yes = "はい",
        .button_no = "いいえ",
};

inline constexpr SaveDialogText kSaveDialogTextEnglish = {
        .heading_save = "Save",
        .heading_load = "Load",
        .heading_delete = "Delete",
        .legend_enter = "Enter",
        .legend_back = "Back",
        .new_data_title = "New Data",
        .new_data_line = "Create new data",
        .empty_list = "There is no saved data",
        .confirm_save_new = "Save as new data?",
        .confirm_load_new = "Create new data?",
        .confirm_overwrite = "Overwrite this data?",
        .confirm_load = "Load this data?",
        .confirm_delete = "Delete this data?",
        .error_no_space = "There is not enough free space.",
        .error_need_space_label = "Space needed: ",
        .error_failure = "Saving or loading failed.",
        .error_broken = "The saved data is corrupted.",
        .error_no_data = "The saved data was not found.",
        .button_yes = "Yes",
        .button_no = "No",
};

inline constexpr std::string_view kButtonOk = "OK";

// The strings in use; Japanese until set. Set once before the guest runs.
const SaveDialogText& saveDialogText();
void setSaveDialogText(const SaveDialogText& text);

// Decimal units as RPCS3: ceil(bytes / 1000) "N KB"; above 1000 KB, ceil(KB / 1000) "N MB".
std::string formatSaveSize(std::uint64_t bytes);
// Locale-independent "YYYY/MM/DD  HH:MM" (zero-padded, two spaces) of a broken-down local time.
std::string formatSaveDate(const std::tm& local);
// Row line 2: date, three spaces, size.
std::string saveRowInfo(const std::tm& local_mtime, std::uint64_t bytes);
// Confirmation text: `question`, blank line, then title, subtitle, date, size each on a line, blank line, detail.
// An empty field keeps its line.
std::string saveConfirmText(std::string_view question, std::string_view title, std::string_view subtitle,
                            std::string_view date, std::string_view size, std::string_view detail);
// The OK-dialog text for a CBRESULT error; nullopt for results without a dialog (PARAM error).
// ERR_INVALID returns `invalid_msg` as given (empty when the game's pointer is null).
std::optional<std::string> saveErrorText(std::int32_t cb_result, std::int32_t need_kb, std::string_view invalid_msg);

}  // namespace tox2
