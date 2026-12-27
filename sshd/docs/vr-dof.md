# Depth of field, haze and full-screen panes in stereo

**Background blur.** In story scenes the game blurs what is far away with a screen-filling quad (fragment hash `5baac408d0a0e46e`). Drawn with the eye transform it lands as an enlarged, see-through second picture. In stereo it is left out by default; the VR menu's "Cutscene blur" (`vr_cut_blur`, `LARECOMP_SSHD_DOF=0/1`) draws it 1:1 over each eye instead. Bloom has its own composite and stays. Flat play is unchanged. The blur passes still run.

**Story haze.** Six haze draws (hashes `cde75c4eaaf4d626`, `95457dc55459daeb`) make a lighter 16:9 rectangle over each eye. They are left out in stereo (`LARECOMP_SSHD_HAZE=1` draws them). Whether the edge shows in a headset was not checked.

**Letterbox bars.** In stereo (`hud_flat_pane` in `runtime/nvn/vulkan/exec.c`) an untextured full-width pane, at most half the height and flush with the top or bottom, is not drawn; a pane covering the whole screen is drawn over the whole eye. No full-screen pane was seen, so that second rule is unproven.
