// "Saves" on the start screen's Prelaunch tab: the automatic backups (sshd/stream/saves_backup.h) and "Restore a backup". The backups are made before a co-op session
// starts and when it ends, and once a day at the start of the app; the newest 10 are kept (at least 3 different days). A restore backs up the saves it replaces first
// (reason "before-restore"), so it can be undone from the same list. Drawn only while the tab is open; the list is read at most every 2 s.
#include <stdio.h>
#include <string.h>
#include <string>
#include <time.h>

#include "imgui.h"

extern "C" {
#include "../../sshd/stream/saves_backup.h"
}

void saves_restore_section(float sc) {
    static SavesBackup bk[12];
    static int bn = -1;
    static double bk_at = -1e9;
    static std::string pick, msg;
    static bool failed;
    double now_s = ImGui::GetTime();
    if (bn < 0 || now_s - bk_at > 2.0) bn = saves_backup_list(bk, 12), bk_at = now_s;   // (the base folder and lock are set at app start: runtime/main.c)
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("Your saves are copied before and after every co-op session and once a day (the newest 10 are kept, from at least 3 different days).");
    ImGui::PopTextWrapPos();
    if (bn == 0) ImGui::TextDisabled("No backups yet.");
    for (int i = 0; i < bn && i < 10; i++) {
        char day[40], lab[160];
        struct tm tm;
        time_t tt = (time_t)bk[i].when;
#ifdef _WIN32
        localtime_s(&tm, &tt);
#else
        localtime_r(&tt, &tm);
#endif
        strftime(day, sizeof day, "%Y-%m-%d %H:%M", &tm);
        snprintf(lab, sizeof lab, "Restore##bk%d", i);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s   (%s)", day, bk[i].reason);
        ImGui::SameLine(420 * sc);
        if (ImGui::Button(lab)) pick = bk[i].name, ImGui::OpenPopup("##restorebk");
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##restorebk", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.38f, 1), "Restore this backup?");
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 640 * sc);
        ImGui::TextUnformatted("Your saves now (the game's saves and the co-op session) are replaced by this backup. The saves now are backed up first, so this can be undone from the list.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button("Restore", ImVec2(200 * sc, 0))) {
            bool ok = saves_backup_restore(pick.c_str());
            msg = ok ? "Backup restored. Start the game to play with it." : "Could not restore that backup.";
            failed = !ok;
            bn = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Keep my saves", ImVec2(200 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!msg.empty()) ImGui::TextColored(failed ? ImVec4(1, 0.5f, 0.4f, 1) : ImVec4(0.45f, 0.92f, 0.65f, 1), "%s", msg.c_str());
}
