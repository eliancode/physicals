// The preset files embedded in this program, one array per file, families and files sorted by name.
// Only presets.c includes this. A test compares it with server/presets/: when a preset is added or removed there,
// add or remove it here too.
#pragma once

static const unsigned char f0_filament_abs[] = {
#embed "../../presets/anycubic-kobra-2-pro/filament_ABS.json"
};
static const unsigned char f0_filament_asa[] = {
#embed "../../presets/anycubic-kobra-2-pro/filament_ASA.json"
};
static const unsigned char f0_filament_petg[] = {
#embed "../../presets/anycubic-kobra-2-pro/filament_PETG.json"
};
static const unsigned char f0_filament_pla[] = {
#embed "../../presets/anycubic-kobra-2-pro/filament_PLA.json"
};
static const unsigned char f0_filament_tpu[] = {
#embed "../../presets/anycubic-kobra-2-pro/filament_TPU.json"
};
static const unsigned char f0_machine[] = {
#embed "../../presets/anycubic-kobra-2-pro/machine.json"
};
static const unsigned char f0_process_extra_draft[] = {
#embed "../../presets/anycubic-kobra-2-pro/process_extra_draft.json"
};
static const unsigned char f0_process_optimal[] = {
#embed "../../presets/anycubic-kobra-2-pro/process_optimal.json"
};
static const unsigned char f0_process_standard[] = {
#embed "../../presets/anycubic-kobra-2-pro/process_standard.json"
};
static const PresetFile files0[] = {
    {"filament_ABS.json", f0_filament_abs, sizeof f0_filament_abs},
    {"filament_ASA.json", f0_filament_asa, sizeof f0_filament_asa},
    {"filament_PETG.json", f0_filament_petg, sizeof f0_filament_petg},
    {"filament_PLA.json", f0_filament_pla, sizeof f0_filament_pla},
    {"filament_TPU.json", f0_filament_tpu, sizeof f0_filament_tpu},
    {"machine.json", f0_machine, sizeof f0_machine},
    {"process_extra_draft.json", f0_process_extra_draft, sizeof f0_process_extra_draft},
    {"process_optimal.json", f0_process_optimal, sizeof f0_process_optimal},
    {"process_standard.json", f0_process_standard, sizeof f0_process_standard},
};
static const unsigned char f1_filament_abs[] = {
#embed "../../presets/anycubic-kobra-3-max/filament_ABS.json"
};
static const unsigned char f1_filament_petg[] = {
#embed "../../presets/anycubic-kobra-3-max/filament_PETG.json"
};
static const unsigned char f1_filament_pla[] = {
#embed "../../presets/anycubic-kobra-3-max/filament_PLA.json"
};
static const unsigned char f1_filament_tpu[] = {
#embed "../../presets/anycubic-kobra-3-max/filament_TPU.json"
};
static const unsigned char f1_machine[] = {
#embed "../../presets/anycubic-kobra-3-max/machine.json"
};
static const unsigned char f1_process_draft[] = {
#embed "../../presets/anycubic-kobra-3-max/process_draft.json"
};
static const unsigned char f1_process_extra_draft[] = {
#embed "../../presets/anycubic-kobra-3-max/process_extra_draft.json"
};
static const unsigned char f1_process_fine[] = {
#embed "../../presets/anycubic-kobra-3-max/process_fine.json"
};
static const unsigned char f1_process_optimal[] = {
#embed "../../presets/anycubic-kobra-3-max/process_optimal.json"
};
static const unsigned char f1_process_standard[] = {
#embed "../../presets/anycubic-kobra-3-max/process_standard.json"
};
static const PresetFile files1[] = {
    {"filament_ABS.json", f1_filament_abs, sizeof f1_filament_abs},
    {"filament_PETG.json", f1_filament_petg, sizeof f1_filament_petg},
    {"filament_PLA.json", f1_filament_pla, sizeof f1_filament_pla},
    {"filament_TPU.json", f1_filament_tpu, sizeof f1_filament_tpu},
    {"machine.json", f1_machine, sizeof f1_machine},
    {"process_draft.json", f1_process_draft, sizeof f1_process_draft},
    {"process_extra_draft.json", f1_process_extra_draft, sizeof f1_process_extra_draft},
    {"process_fine.json", f1_process_fine, sizeof f1_process_fine},
    {"process_optimal.json", f1_process_optimal, sizeof f1_process_optimal},
    {"process_standard.json", f1_process_standard, sizeof f1_process_standard},
};
static const unsigned char f2_filament_abs[] = {
#embed "../../presets/anycubic-kobra-s1/filament_ABS.json"
};
static const unsigned char f2_filament_asa[] = {
#embed "../../presets/anycubic-kobra-s1/filament_ASA.json"
};
static const unsigned char f2_filament_petg[] = {
#embed "../../presets/anycubic-kobra-s1/filament_PETG.json"
};
static const unsigned char f2_filament_pla[] = {
#embed "../../presets/anycubic-kobra-s1/filament_PLA.json"
};
static const unsigned char f2_filament_tpu[] = {
#embed "../../presets/anycubic-kobra-s1/filament_TPU.json"
};
static const unsigned char f2_machine[] = {
#embed "../../presets/anycubic-kobra-s1/machine.json"
};
static const unsigned char f2_process_standard[] = {
#embed "../../presets/anycubic-kobra-s1/process_standard.json"
};
static const PresetFile files2[] = {
    {"filament_ABS.json", f2_filament_abs, sizeof f2_filament_abs},
    {"filament_ASA.json", f2_filament_asa, sizeof f2_filament_asa},
    {"filament_PETG.json", f2_filament_petg, sizeof f2_filament_petg},
    {"filament_PLA.json", f2_filament_pla, sizeof f2_filament_pla},
    {"filament_TPU.json", f2_filament_tpu, sizeof f2_filament_tpu},
    {"machine.json", f2_machine, sizeof f2_machine},
    {"process_standard.json", f2_process_standard, sizeof f2_process_standard},
};
static const unsigned char f3_filament_abs[] = {
#embed "../../presets/bambu-a1/filament_ABS.json"
};
static const unsigned char f3_filament_asa[] = {
#embed "../../presets/bambu-a1/filament_ASA.json"
};
static const unsigned char f3_filament_pa_cf[] = {
#embed "../../presets/bambu-a1/filament_PA-CF.json"
};
static const unsigned char f3_filament_petg_cf[] = {
#embed "../../presets/bambu-a1/filament_PETG-CF.json"
};
static const unsigned char f3_filament_petg[] = {
#embed "../../presets/bambu-a1/filament_PETG.json"
};
static const unsigned char f3_filament_pla_cf[] = {
#embed "../../presets/bambu-a1/filament_PLA-CF.json"
};
static const unsigned char f3_filament_pla[] = {
#embed "../../presets/bambu-a1/filament_PLA.json"
};
static const unsigned char f3_filament_tpu[] = {
#embed "../../presets/bambu-a1/filament_TPU.json"
};
static const unsigned char f3_machine[] = {
#embed "../../presets/bambu-a1/machine.json"
};
static const unsigned char f3_process_draft[] = {
#embed "../../presets/bambu-a1/process_draft.json"
};
static const unsigned char f3_process_extra_draft[] = {
#embed "../../presets/bambu-a1/process_extra_draft.json"
};
static const unsigned char f3_process_fine[] = {
#embed "../../presets/bambu-a1/process_fine.json"
};
static const unsigned char f3_process_optimal[] = {
#embed "../../presets/bambu-a1/process_optimal.json"
};
static const unsigned char f3_process_standard[] = {
#embed "../../presets/bambu-a1/process_standard.json"
};
static const unsigned char f3_process_strength[] = {
#embed "../../presets/bambu-a1/process_strength.json"
};
static const PresetFile files3[] = {
    {"filament_ABS.json", f3_filament_abs, sizeof f3_filament_abs},
    {"filament_ASA.json", f3_filament_asa, sizeof f3_filament_asa},
    {"filament_PA-CF.json", f3_filament_pa_cf, sizeof f3_filament_pa_cf},
    {"filament_PETG-CF.json", f3_filament_petg_cf, sizeof f3_filament_petg_cf},
    {"filament_PETG.json", f3_filament_petg, sizeof f3_filament_petg},
    {"filament_PLA-CF.json", f3_filament_pla_cf, sizeof f3_filament_pla_cf},
    {"filament_PLA.json", f3_filament_pla, sizeof f3_filament_pla},
    {"filament_TPU.json", f3_filament_tpu, sizeof f3_filament_tpu},
    {"machine.json", f3_machine, sizeof f3_machine},
    {"process_draft.json", f3_process_draft, sizeof f3_process_draft},
    {"process_extra_draft.json", f3_process_extra_draft, sizeof f3_process_extra_draft},
    {"process_fine.json", f3_process_fine, sizeof f3_process_fine},
    {"process_optimal.json", f3_process_optimal, sizeof f3_process_optimal},
    {"process_standard.json", f3_process_standard, sizeof f3_process_standard},
    {"process_strength.json", f3_process_strength, sizeof f3_process_strength},
};
static const unsigned char f4_filament_petg_cf[] = {
#embed "../../presets/bambu-a1-mini/filament_PETG-CF.json"
};
static const unsigned char f4_filament_petg[] = {
#embed "../../presets/bambu-a1-mini/filament_PETG.json"
};
static const unsigned char f4_filament_pla_cf[] = {
#embed "../../presets/bambu-a1-mini/filament_PLA-CF.json"
};
static const unsigned char f4_filament_pla[] = {
#embed "../../presets/bambu-a1-mini/filament_PLA.json"
};
static const unsigned char f4_filament_tpu[] = {
#embed "../../presets/bambu-a1-mini/filament_TPU.json"
};
static const unsigned char f4_machine[] = {
#embed "../../presets/bambu-a1-mini/machine.json"
};
static const unsigned char f4_process_draft[] = {
#embed "../../presets/bambu-a1-mini/process_draft.json"
};
static const unsigned char f4_process_extra_draft[] = {
#embed "../../presets/bambu-a1-mini/process_extra_draft.json"
};
static const unsigned char f4_process_fine[] = {
#embed "../../presets/bambu-a1-mini/process_fine.json"
};
static const unsigned char f4_process_optimal[] = {
#embed "../../presets/bambu-a1-mini/process_optimal.json"
};
static const unsigned char f4_process_standard[] = {
#embed "../../presets/bambu-a1-mini/process_standard.json"
};
static const unsigned char f4_process_strength[] = {
#embed "../../presets/bambu-a1-mini/process_strength.json"
};
static const PresetFile files4[] = {
    {"filament_PETG-CF.json", f4_filament_petg_cf, sizeof f4_filament_petg_cf},
    {"filament_PETG.json", f4_filament_petg, sizeof f4_filament_petg},
    {"filament_PLA-CF.json", f4_filament_pla_cf, sizeof f4_filament_pla_cf},
    {"filament_PLA.json", f4_filament_pla, sizeof f4_filament_pla},
    {"filament_TPU.json", f4_filament_tpu, sizeof f4_filament_tpu},
    {"machine.json", f4_machine, sizeof f4_machine},
    {"process_draft.json", f4_process_draft, sizeof f4_process_draft},
    {"process_extra_draft.json", f4_process_extra_draft, sizeof f4_process_extra_draft},
    {"process_fine.json", f4_process_fine, sizeof f4_process_fine},
    {"process_optimal.json", f4_process_optimal, sizeof f4_process_optimal},
    {"process_standard.json", f4_process_standard, sizeof f4_process_standard},
    {"process_strength.json", f4_process_strength, sizeof f4_process_strength},
};
static const unsigned char f5_filament_abs[] = {
#embed "../../presets/bambu-h2d/filament_ABS.json"
};
static const unsigned char f5_filament_asa[] = {
#embed "../../presets/bambu-h2d/filament_ASA.json"
};
static const unsigned char f5_filament_pa_cf[] = {
#embed "../../presets/bambu-h2d/filament_PA-CF.json"
};
static const unsigned char f5_filament_petg_cf[] = {
#embed "../../presets/bambu-h2d/filament_PETG-CF.json"
};
static const unsigned char f5_filament_petg[] = {
#embed "../../presets/bambu-h2d/filament_PETG.json"
};
static const unsigned char f5_filament_pla_cf[] = {
#embed "../../presets/bambu-h2d/filament_PLA-CF.json"
};
static const unsigned char f5_filament_pla[] = {
#embed "../../presets/bambu-h2d/filament_PLA.json"
};
static const unsigned char f5_filament_tpu[] = {
#embed "../../presets/bambu-h2d/filament_TPU.json"
};
static const unsigned char f5_machine[] = {
#embed "../../presets/bambu-h2d/machine.json"
};
static const unsigned char f5_process_draft[] = {
#embed "../../presets/bambu-h2d/process_draft.json"
};
static const unsigned char f5_process_fine[] = {
#embed "../../presets/bambu-h2d/process_fine.json"
};
static const unsigned char f5_process_optimal[] = {
#embed "../../presets/bambu-h2d/process_optimal.json"
};
static const unsigned char f5_process_standard[] = {
#embed "../../presets/bambu-h2d/process_standard.json"
};
static const unsigned char f5_process_strength[] = {
#embed "../../presets/bambu-h2d/process_strength.json"
};
static const PresetFile files5[] = {
    {"filament_ABS.json", f5_filament_abs, sizeof f5_filament_abs},
    {"filament_ASA.json", f5_filament_asa, sizeof f5_filament_asa},
    {"filament_PA-CF.json", f5_filament_pa_cf, sizeof f5_filament_pa_cf},
    {"filament_PETG-CF.json", f5_filament_petg_cf, sizeof f5_filament_petg_cf},
    {"filament_PETG.json", f5_filament_petg, sizeof f5_filament_petg},
    {"filament_PLA-CF.json", f5_filament_pla_cf, sizeof f5_filament_pla_cf},
    {"filament_PLA.json", f5_filament_pla, sizeof f5_filament_pla},
    {"filament_TPU.json", f5_filament_tpu, sizeof f5_filament_tpu},
    {"machine.json", f5_machine, sizeof f5_machine},
    {"process_draft.json", f5_process_draft, sizeof f5_process_draft},
    {"process_fine.json", f5_process_fine, sizeof f5_process_fine},
    {"process_optimal.json", f5_process_optimal, sizeof f5_process_optimal},
    {"process_standard.json", f5_process_standard, sizeof f5_process_standard},
    {"process_strength.json", f5_process_strength, sizeof f5_process_strength},
};
static const unsigned char f6_filament_abs[] = {
#embed "../../presets/bambu-h2s/filament_ABS.json"
};
static const unsigned char f6_filament_asa[] = {
#embed "../../presets/bambu-h2s/filament_ASA.json"
};
static const unsigned char f6_filament_pa_cf[] = {
#embed "../../presets/bambu-h2s/filament_PA-CF.json"
};
static const unsigned char f6_filament_petg_cf[] = {
#embed "../../presets/bambu-h2s/filament_PETG-CF.json"
};
static const unsigned char f6_filament_petg[] = {
#embed "../../presets/bambu-h2s/filament_PETG.json"
};
static const unsigned char f6_filament_pla_cf[] = {
#embed "../../presets/bambu-h2s/filament_PLA-CF.json"
};
static const unsigned char f6_filament_pla[] = {
#embed "../../presets/bambu-h2s/filament_PLA.json"
};
static const unsigned char f6_filament_tpu[] = {
#embed "../../presets/bambu-h2s/filament_TPU.json"
};
static const unsigned char f6_machine[] = {
#embed "../../presets/bambu-h2s/machine.json"
};
static const unsigned char f6_process_draft[] = {
#embed "../../presets/bambu-h2s/process_draft.json"
};
static const unsigned char f6_process_fine[] = {
#embed "../../presets/bambu-h2s/process_fine.json"
};
static const unsigned char f6_process_optimal[] = {
#embed "../../presets/bambu-h2s/process_optimal.json"
};
static const unsigned char f6_process_standard[] = {
#embed "../../presets/bambu-h2s/process_standard.json"
};
static const PresetFile files6[] = {
    {"filament_ABS.json", f6_filament_abs, sizeof f6_filament_abs},
    {"filament_ASA.json", f6_filament_asa, sizeof f6_filament_asa},
    {"filament_PA-CF.json", f6_filament_pa_cf, sizeof f6_filament_pa_cf},
    {"filament_PETG-CF.json", f6_filament_petg_cf, sizeof f6_filament_petg_cf},
    {"filament_PETG.json", f6_filament_petg, sizeof f6_filament_petg},
    {"filament_PLA-CF.json", f6_filament_pla_cf, sizeof f6_filament_pla_cf},
    {"filament_PLA.json", f6_filament_pla, sizeof f6_filament_pla},
    {"filament_TPU.json", f6_filament_tpu, sizeof f6_filament_tpu},
    {"machine.json", f6_machine, sizeof f6_machine},
    {"process_draft.json", f6_process_draft, sizeof f6_process_draft},
    {"process_fine.json", f6_process_fine, sizeof f6_process_fine},
    {"process_optimal.json", f6_process_optimal, sizeof f6_process_optimal},
    {"process_standard.json", f6_process_standard, sizeof f6_process_standard},
};
static const unsigned char f7_filament_abs[] = {
#embed "../../presets/bambu-p1p/filament_ABS.json"
};
static const unsigned char f7_filament_asa[] = {
#embed "../../presets/bambu-p1p/filament_ASA.json"
};
static const unsigned char f7_filament_pa_cf[] = {
#embed "../../presets/bambu-p1p/filament_PA-CF.json"
};
static const unsigned char f7_filament_petg_cf[] = {
#embed "../../presets/bambu-p1p/filament_PETG-CF.json"
};
static const unsigned char f7_filament_petg[] = {
#embed "../../presets/bambu-p1p/filament_PETG.json"
};
static const unsigned char f7_filament_pla_cf[] = {
#embed "../../presets/bambu-p1p/filament_PLA-CF.json"
};
static const unsigned char f7_filament_pla[] = {
#embed "../../presets/bambu-p1p/filament_PLA.json"
};
static const unsigned char f7_filament_tpu[] = {
#embed "../../presets/bambu-p1p/filament_TPU.json"
};
static const unsigned char f7_machine[] = {
#embed "../../presets/bambu-p1p/machine.json"
};
static const unsigned char f7_process_draft[] = {
#embed "../../presets/bambu-p1p/process_draft.json"
};
static const unsigned char f7_process_extra_draft[] = {
#embed "../../presets/bambu-p1p/process_extra_draft.json"
};
static const unsigned char f7_process_fine[] = {
#embed "../../presets/bambu-p1p/process_fine.json"
};
static const unsigned char f7_process_optimal[] = {
#embed "../../presets/bambu-p1p/process_optimal.json"
};
static const unsigned char f7_process_standard[] = {
#embed "../../presets/bambu-p1p/process_standard.json"
};
static const unsigned char f7_process_strength[] = {
#embed "../../presets/bambu-p1p/process_strength.json"
};
static const PresetFile files7[] = {
    {"filament_ABS.json", f7_filament_abs, sizeof f7_filament_abs},
    {"filament_ASA.json", f7_filament_asa, sizeof f7_filament_asa},
    {"filament_PA-CF.json", f7_filament_pa_cf, sizeof f7_filament_pa_cf},
    {"filament_PETG-CF.json", f7_filament_petg_cf, sizeof f7_filament_petg_cf},
    {"filament_PETG.json", f7_filament_petg, sizeof f7_filament_petg},
    {"filament_PLA-CF.json", f7_filament_pla_cf, sizeof f7_filament_pla_cf},
    {"filament_PLA.json", f7_filament_pla, sizeof f7_filament_pla},
    {"filament_TPU.json", f7_filament_tpu, sizeof f7_filament_tpu},
    {"machine.json", f7_machine, sizeof f7_machine},
    {"process_draft.json", f7_process_draft, sizeof f7_process_draft},
    {"process_extra_draft.json", f7_process_extra_draft, sizeof f7_process_extra_draft},
    {"process_fine.json", f7_process_fine, sizeof f7_process_fine},
    {"process_optimal.json", f7_process_optimal, sizeof f7_process_optimal},
    {"process_standard.json", f7_process_standard, sizeof f7_process_standard},
    {"process_strength.json", f7_process_strength, sizeof f7_process_strength},
};
static const unsigned char f8_filament_abs[] = {
#embed "../../presets/bambu-p1s/filament_ABS.json"
};
static const unsigned char f8_filament_asa[] = {
#embed "../../presets/bambu-p1s/filament_ASA.json"
};
static const unsigned char f8_filament_pa_cf[] = {
#embed "../../presets/bambu-p1s/filament_PA-CF.json"
};
static const unsigned char f8_filament_petg_cf[] = {
#embed "../../presets/bambu-p1s/filament_PETG-CF.json"
};
static const unsigned char f8_filament_petg[] = {
#embed "../../presets/bambu-p1s/filament_PETG.json"
};
static const unsigned char f8_filament_pla_cf[] = {
#embed "../../presets/bambu-p1s/filament_PLA-CF.json"
};
static const unsigned char f8_filament_pla[] = {
#embed "../../presets/bambu-p1s/filament_PLA.json"
};
static const unsigned char f8_filament_tpu[] = {
#embed "../../presets/bambu-p1s/filament_TPU.json"
};
static const unsigned char f8_machine[] = {
#embed "../../presets/bambu-p1s/machine.json"
};
static const unsigned char f8_process_draft[] = {
#embed "../../presets/bambu-p1s/process_draft.json"
};
static const unsigned char f8_process_extra_draft[] = {
#embed "../../presets/bambu-p1s/process_extra_draft.json"
};
static const unsigned char f8_process_fine[] = {
#embed "../../presets/bambu-p1s/process_fine.json"
};
static const unsigned char f8_process_optimal[] = {
#embed "../../presets/bambu-p1s/process_optimal.json"
};
static const unsigned char f8_process_standard[] = {
#embed "../../presets/bambu-p1s/process_standard.json"
};
static const unsigned char f8_process_strength[] = {
#embed "../../presets/bambu-p1s/process_strength.json"
};
static const PresetFile files8[] = {
    {"filament_ABS.json", f8_filament_abs, sizeof f8_filament_abs},
    {"filament_ASA.json", f8_filament_asa, sizeof f8_filament_asa},
    {"filament_PA-CF.json", f8_filament_pa_cf, sizeof f8_filament_pa_cf},
    {"filament_PETG-CF.json", f8_filament_petg_cf, sizeof f8_filament_petg_cf},
    {"filament_PETG.json", f8_filament_petg, sizeof f8_filament_petg},
    {"filament_PLA-CF.json", f8_filament_pla_cf, sizeof f8_filament_pla_cf},
    {"filament_PLA.json", f8_filament_pla, sizeof f8_filament_pla},
    {"filament_TPU.json", f8_filament_tpu, sizeof f8_filament_tpu},
    {"machine.json", f8_machine, sizeof f8_machine},
    {"process_draft.json", f8_process_draft, sizeof f8_process_draft},
    {"process_extra_draft.json", f8_process_extra_draft, sizeof f8_process_extra_draft},
    {"process_fine.json", f8_process_fine, sizeof f8_process_fine},
    {"process_optimal.json", f8_process_optimal, sizeof f8_process_optimal},
    {"process_standard.json", f8_process_standard, sizeof f8_process_standard},
    {"process_strength.json", f8_process_strength, sizeof f8_process_strength},
};
static const unsigned char f9_filament_abs[] = {
#embed "../../presets/bambu-p2s/filament_ABS.json"
};
static const unsigned char f9_filament_asa[] = {
#embed "../../presets/bambu-p2s/filament_ASA.json"
};
static const unsigned char f9_filament_pa_cf[] = {
#embed "../../presets/bambu-p2s/filament_PA-CF.json"
};
static const unsigned char f9_filament_petg_cf[] = {
#embed "../../presets/bambu-p2s/filament_PETG-CF.json"
};
static const unsigned char f9_filament_petg[] = {
#embed "../../presets/bambu-p2s/filament_PETG.json"
};
static const unsigned char f9_filament_pla_cf[] = {
#embed "../../presets/bambu-p2s/filament_PLA-CF.json"
};
static const unsigned char f9_filament_pla[] = {
#embed "../../presets/bambu-p2s/filament_PLA.json"
};
static const unsigned char f9_filament_tpu[] = {
#embed "../../presets/bambu-p2s/filament_TPU.json"
};
static const unsigned char f9_machine[] = {
#embed "../../presets/bambu-p2s/machine.json"
};
static const unsigned char f9_process_draft[] = {
#embed "../../presets/bambu-p2s/process_draft.json"
};
static const unsigned char f9_process_fine[] = {
#embed "../../presets/bambu-p2s/process_fine.json"
};
static const unsigned char f9_process_optimal[] = {
#embed "../../presets/bambu-p2s/process_optimal.json"
};
static const unsigned char f9_process_standard[] = {
#embed "../../presets/bambu-p2s/process_standard.json"
};
static const PresetFile files9[] = {
    {"filament_ABS.json", f9_filament_abs, sizeof f9_filament_abs},
    {"filament_ASA.json", f9_filament_asa, sizeof f9_filament_asa},
    {"filament_PA-CF.json", f9_filament_pa_cf, sizeof f9_filament_pa_cf},
    {"filament_PETG-CF.json", f9_filament_petg_cf, sizeof f9_filament_petg_cf},
    {"filament_PETG.json", f9_filament_petg, sizeof f9_filament_petg},
    {"filament_PLA-CF.json", f9_filament_pla_cf, sizeof f9_filament_pla_cf},
    {"filament_PLA.json", f9_filament_pla, sizeof f9_filament_pla},
    {"filament_TPU.json", f9_filament_tpu, sizeof f9_filament_tpu},
    {"machine.json", f9_machine, sizeof f9_machine},
    {"process_draft.json", f9_process_draft, sizeof f9_process_draft},
    {"process_fine.json", f9_process_fine, sizeof f9_process_fine},
    {"process_optimal.json", f9_process_optimal, sizeof f9_process_optimal},
    {"process_standard.json", f9_process_standard, sizeof f9_process_standard},
};
static const unsigned char f10_filament_abs[] = {
#embed "../../presets/bambu-x1c/filament_ABS.json"
};
static const unsigned char f10_filament_asa[] = {
#embed "../../presets/bambu-x1c/filament_ASA.json"
};
static const unsigned char f10_filament_pa_cf[] = {
#embed "../../presets/bambu-x1c/filament_PA-CF.json"
};
static const unsigned char f10_filament_petg_cf[] = {
#embed "../../presets/bambu-x1c/filament_PETG-CF.json"
};
static const unsigned char f10_filament_petg[] = {
#embed "../../presets/bambu-x1c/filament_PETG.json"
};
static const unsigned char f10_filament_pla_cf[] = {
#embed "../../presets/bambu-x1c/filament_PLA-CF.json"
};
static const unsigned char f10_filament_pla[] = {
#embed "../../presets/bambu-x1c/filament_PLA.json"
};
static const unsigned char f10_filament_tpu[] = {
#embed "../../presets/bambu-x1c/filament_TPU.json"
};
static const unsigned char f10_machine[] = {
#embed "../../presets/bambu-x1c/machine.json"
};
static const unsigned char f10_process_draft[] = {
#embed "../../presets/bambu-x1c/process_draft.json"
};
static const unsigned char f10_process_extra_draft[] = {
#embed "../../presets/bambu-x1c/process_extra_draft.json"
};
static const unsigned char f10_process_fine[] = {
#embed "../../presets/bambu-x1c/process_fine.json"
};
static const unsigned char f10_process_optimal[] = {
#embed "../../presets/bambu-x1c/process_optimal.json"
};
static const unsigned char f10_process_standard[] = {
#embed "../../presets/bambu-x1c/process_standard.json"
};
static const unsigned char f10_process_strength[] = {
#embed "../../presets/bambu-x1c/process_strength.json"
};
static const PresetFile files10[] = {
    {"filament_ABS.json", f10_filament_abs, sizeof f10_filament_abs},
    {"filament_ASA.json", f10_filament_asa, sizeof f10_filament_asa},
    {"filament_PA-CF.json", f10_filament_pa_cf, sizeof f10_filament_pa_cf},
    {"filament_PETG-CF.json", f10_filament_petg_cf, sizeof f10_filament_petg_cf},
    {"filament_PETG.json", f10_filament_petg, sizeof f10_filament_petg},
    {"filament_PLA-CF.json", f10_filament_pla_cf, sizeof f10_filament_pla_cf},
    {"filament_PLA.json", f10_filament_pla, sizeof f10_filament_pla},
    {"filament_TPU.json", f10_filament_tpu, sizeof f10_filament_tpu},
    {"machine.json", f10_machine, sizeof f10_machine},
    {"process_draft.json", f10_process_draft, sizeof f10_process_draft},
    {"process_extra_draft.json", f10_process_extra_draft, sizeof f10_process_extra_draft},
    {"process_fine.json", f10_process_fine, sizeof f10_process_fine},
    {"process_optimal.json", f10_process_optimal, sizeof f10_process_optimal},
    {"process_standard.json", f10_process_standard, sizeof f10_process_standard},
    {"process_strength.json", f10_process_strength, sizeof f10_process_strength},
};
static const unsigned char f11_filament_abs[] = {
#embed "../../presets/bambu-x1e/filament_ABS.json"
};
static const unsigned char f11_filament_asa[] = {
#embed "../../presets/bambu-x1e/filament_ASA.json"
};
static const unsigned char f11_filament_pa_cf[] = {
#embed "../../presets/bambu-x1e/filament_PA-CF.json"
};
static const unsigned char f11_filament_petg_cf[] = {
#embed "../../presets/bambu-x1e/filament_PETG-CF.json"
};
static const unsigned char f11_filament_petg[] = {
#embed "../../presets/bambu-x1e/filament_PETG.json"
};
static const unsigned char f11_filament_pla_cf[] = {
#embed "../../presets/bambu-x1e/filament_PLA-CF.json"
};
static const unsigned char f11_filament_pla[] = {
#embed "../../presets/bambu-x1e/filament_PLA.json"
};
static const unsigned char f11_filament_tpu[] = {
#embed "../../presets/bambu-x1e/filament_TPU.json"
};
static const unsigned char f11_machine[] = {
#embed "../../presets/bambu-x1e/machine.json"
};
static const unsigned char f11_process_draft[] = {
#embed "../../presets/bambu-x1e/process_draft.json"
};
static const unsigned char f11_process_extra_draft[] = {
#embed "../../presets/bambu-x1e/process_extra_draft.json"
};
static const unsigned char f11_process_fine[] = {
#embed "../../presets/bambu-x1e/process_fine.json"
};
static const unsigned char f11_process_optimal[] = {
#embed "../../presets/bambu-x1e/process_optimal.json"
};
static const unsigned char f11_process_standard[] = {
#embed "../../presets/bambu-x1e/process_standard.json"
};
static const unsigned char f11_process_strength[] = {
#embed "../../presets/bambu-x1e/process_strength.json"
};
static const PresetFile files11[] = {
    {"filament_ABS.json", f11_filament_abs, sizeof f11_filament_abs},
    {"filament_ASA.json", f11_filament_asa, sizeof f11_filament_asa},
    {"filament_PA-CF.json", f11_filament_pa_cf, sizeof f11_filament_pa_cf},
    {"filament_PETG-CF.json", f11_filament_petg_cf, sizeof f11_filament_petg_cf},
    {"filament_PETG.json", f11_filament_petg, sizeof f11_filament_petg},
    {"filament_PLA-CF.json", f11_filament_pla_cf, sizeof f11_filament_pla_cf},
    {"filament_PLA.json", f11_filament_pla, sizeof f11_filament_pla},
    {"filament_TPU.json", f11_filament_tpu, sizeof f11_filament_tpu},
    {"machine.json", f11_machine, sizeof f11_machine},
    {"process_draft.json", f11_process_draft, sizeof f11_process_draft},
    {"process_extra_draft.json", f11_process_extra_draft, sizeof f11_process_extra_draft},
    {"process_fine.json", f11_process_fine, sizeof f11_process_fine},
    {"process_optimal.json", f11_process_optimal, sizeof f11_process_optimal},
    {"process_standard.json", f11_process_standard, sizeof f11_process_standard},
    {"process_strength.json", f11_process_strength, sizeof f11_process_strength},
};
static const unsigned char f12_filament_abs[] = {
#embed "../../presets/creality-ender3-v2/filament_ABS.json"
};
static const unsigned char f12_filament_asa[] = {
#embed "../../presets/creality-ender3-v2/filament_ASA.json"
};
static const unsigned char f12_filament_pa_cf[] = {
#embed "../../presets/creality-ender3-v2/filament_PA-CF.json"
};
static const unsigned char f12_filament_petg[] = {
#embed "../../presets/creality-ender3-v2/filament_PETG.json"
};
static const unsigned char f12_filament_pla_cf[] = {
#embed "../../presets/creality-ender3-v2/filament_PLA-CF.json"
};
static const unsigned char f12_filament_pla[] = {
#embed "../../presets/creality-ender3-v2/filament_PLA.json"
};
static const unsigned char f12_filament_tpu[] = {
#embed "../../presets/creality-ender3-v2/filament_TPU.json"
};
static const unsigned char f12_machine[] = {
#embed "../../presets/creality-ender3-v2/machine.json"
};
static const unsigned char f12_process_draft[] = {
#embed "../../presets/creality-ender3-v2/process_draft.json"
};
static const unsigned char f12_process_fine[] = {
#embed "../../presets/creality-ender3-v2/process_fine.json"
};
static const unsigned char f12_process_optimal[] = {
#embed "../../presets/creality-ender3-v2/process_optimal.json"
};
static const unsigned char f12_process_standard[] = {
#embed "../../presets/creality-ender3-v2/process_standard.json"
};
static const PresetFile files12[] = {
    {"filament_ABS.json", f12_filament_abs, sizeof f12_filament_abs},
    {"filament_ASA.json", f12_filament_asa, sizeof f12_filament_asa},
    {"filament_PA-CF.json", f12_filament_pa_cf, sizeof f12_filament_pa_cf},
    {"filament_PETG.json", f12_filament_petg, sizeof f12_filament_petg},
    {"filament_PLA-CF.json", f12_filament_pla_cf, sizeof f12_filament_pla_cf},
    {"filament_PLA.json", f12_filament_pla, sizeof f12_filament_pla},
    {"filament_TPU.json", f12_filament_tpu, sizeof f12_filament_tpu},
    {"machine.json", f12_machine, sizeof f12_machine},
    {"process_draft.json", f12_process_draft, sizeof f12_process_draft},
    {"process_fine.json", f12_process_fine, sizeof f12_process_fine},
    {"process_optimal.json", f12_process_optimal, sizeof f12_process_optimal},
    {"process_standard.json", f12_process_standard, sizeof f12_process_standard},
};
static const unsigned char f13_filament_abs[] = {
#embed "../../presets/creality-ender3-v3/filament_ABS.json"
};
static const unsigned char f13_filament_asa[] = {
#embed "../../presets/creality-ender3-v3/filament_ASA.json"
};
static const unsigned char f13_filament_pa_cf[] = {
#embed "../../presets/creality-ender3-v3/filament_PA-CF.json"
};
static const unsigned char f13_filament_petg[] = {
#embed "../../presets/creality-ender3-v3/filament_PETG.json"
};
static const unsigned char f13_filament_pla_cf[] = {
#embed "../../presets/creality-ender3-v3/filament_PLA-CF.json"
};
static const unsigned char f13_filament_pla[] = {
#embed "../../presets/creality-ender3-v3/filament_PLA.json"
};
static const unsigned char f13_filament_tpu[] = {
#embed "../../presets/creality-ender3-v3/filament_TPU.json"
};
static const unsigned char f13_machine[] = {
#embed "../../presets/creality-ender3-v3/machine.json"
};
static const unsigned char f13_process_draft[] = {
#embed "../../presets/creality-ender3-v3/process_draft.json"
};
static const unsigned char f13_process_fine[] = {
#embed "../../presets/creality-ender3-v3/process_fine.json"
};
static const unsigned char f13_process_optimal[] = {
#embed "../../presets/creality-ender3-v3/process_optimal.json"
};
static const unsigned char f13_process_standard[] = {
#embed "../../presets/creality-ender3-v3/process_standard.json"
};
static const PresetFile files13[] = {
    {"filament_ABS.json", f13_filament_abs, sizeof f13_filament_abs},
    {"filament_ASA.json", f13_filament_asa, sizeof f13_filament_asa},
    {"filament_PA-CF.json", f13_filament_pa_cf, sizeof f13_filament_pa_cf},
    {"filament_PETG.json", f13_filament_petg, sizeof f13_filament_petg},
    {"filament_PLA-CF.json", f13_filament_pla_cf, sizeof f13_filament_pla_cf},
    {"filament_PLA.json", f13_filament_pla, sizeof f13_filament_pla},
    {"filament_TPU.json", f13_filament_tpu, sizeof f13_filament_tpu},
    {"machine.json", f13_machine, sizeof f13_machine},
    {"process_draft.json", f13_process_draft, sizeof f13_process_draft},
    {"process_fine.json", f13_process_fine, sizeof f13_process_fine},
    {"process_optimal.json", f13_process_optimal, sizeof f13_process_optimal},
    {"process_standard.json", f13_process_standard, sizeof f13_process_standard},
};
static const unsigned char f14_filament_abs[] = {
#embed "../../presets/creality-ender3-v3-ke/filament_ABS.json"
};
static const unsigned char f14_filament_asa[] = {
#embed "../../presets/creality-ender3-v3-ke/filament_ASA.json"
};
static const unsigned char f14_filament_petg[] = {
#embed "../../presets/creality-ender3-v3-ke/filament_PETG.json"
};
static const unsigned char f14_filament_pla[] = {
#embed "../../presets/creality-ender3-v3-ke/filament_PLA.json"
};
static const unsigned char f14_filament_tpu[] = {
#embed "../../presets/creality-ender3-v3-ke/filament_TPU.json"
};
static const unsigned char f14_machine[] = {
#embed "../../presets/creality-ender3-v3-ke/machine.json"
};
static const unsigned char f14_process_draft[] = {
#embed "../../presets/creality-ender3-v3-ke/process_draft.json"
};
static const unsigned char f14_process_fine[] = {
#embed "../../presets/creality-ender3-v3-ke/process_fine.json"
};
static const unsigned char f14_process_optimal[] = {
#embed "../../presets/creality-ender3-v3-ke/process_optimal.json"
};
static const unsigned char f14_process_standard[] = {
#embed "../../presets/creality-ender3-v3-ke/process_standard.json"
};
static const PresetFile files14[] = {
    {"filament_ABS.json", f14_filament_abs, sizeof f14_filament_abs},
    {"filament_ASA.json", f14_filament_asa, sizeof f14_filament_asa},
    {"filament_PETG.json", f14_filament_petg, sizeof f14_filament_petg},
    {"filament_PLA.json", f14_filament_pla, sizeof f14_filament_pla},
    {"filament_TPU.json", f14_filament_tpu, sizeof f14_filament_tpu},
    {"machine.json", f14_machine, sizeof f14_machine},
    {"process_draft.json", f14_process_draft, sizeof f14_process_draft},
    {"process_fine.json", f14_process_fine, sizeof f14_process_fine},
    {"process_optimal.json", f14_process_optimal, sizeof f14_process_optimal},
    {"process_standard.json", f14_process_standard, sizeof f14_process_standard},
};
static const unsigned char f15_filament_abs[] = {
#embed "../../presets/creality-ender3-v3-se/filament_ABS.json"
};
static const unsigned char f15_filament_asa[] = {
#embed "../../presets/creality-ender3-v3-se/filament_ASA.json"
};
static const unsigned char f15_filament_petg[] = {
#embed "../../presets/creality-ender3-v3-se/filament_PETG.json"
};
static const unsigned char f15_filament_pla[] = {
#embed "../../presets/creality-ender3-v3-se/filament_PLA.json"
};
static const unsigned char f15_filament_tpu[] = {
#embed "../../presets/creality-ender3-v3-se/filament_TPU.json"
};
static const unsigned char f15_machine[] = {
#embed "../../presets/creality-ender3-v3-se/machine.json"
};
static const unsigned char f15_process_draft[] = {
#embed "../../presets/creality-ender3-v3-se/process_draft.json"
};
static const unsigned char f15_process_fine[] = {
#embed "../../presets/creality-ender3-v3-se/process_fine.json"
};
static const unsigned char f15_process_optimal[] = {
#embed "../../presets/creality-ender3-v3-se/process_optimal.json"
};
static const unsigned char f15_process_standard[] = {
#embed "../../presets/creality-ender3-v3-se/process_standard.json"
};
static const PresetFile files15[] = {
    {"filament_ABS.json", f15_filament_abs, sizeof f15_filament_abs},
    {"filament_ASA.json", f15_filament_asa, sizeof f15_filament_asa},
    {"filament_PETG.json", f15_filament_petg, sizeof f15_filament_petg},
    {"filament_PLA.json", f15_filament_pla, sizeof f15_filament_pla},
    {"filament_TPU.json", f15_filament_tpu, sizeof f15_filament_tpu},
    {"machine.json", f15_machine, sizeof f15_machine},
    {"process_draft.json", f15_process_draft, sizeof f15_process_draft},
    {"process_fine.json", f15_process_fine, sizeof f15_process_fine},
    {"process_optimal.json", f15_process_optimal, sizeof f15_process_optimal},
    {"process_standard.json", f15_process_standard, sizeof f15_process_standard},
};
static const unsigned char f16_filament_abs[] = {
#embed "../../presets/creality-hi/filament_ABS.json"
};
static const unsigned char f16_filament_asa[] = {
#embed "../../presets/creality-hi/filament_ASA.json"
};
static const unsigned char f16_filament_petg_cf[] = {
#embed "../../presets/creality-hi/filament_PETG-CF.json"
};
static const unsigned char f16_filament_petg[] = {
#embed "../../presets/creality-hi/filament_PETG.json"
};
static const unsigned char f16_filament_pla_cf[] = {
#embed "../../presets/creality-hi/filament_PLA-CF.json"
};
static const unsigned char f16_filament_pla[] = {
#embed "../../presets/creality-hi/filament_PLA.json"
};
static const unsigned char f16_filament_tpu[] = {
#embed "../../presets/creality-hi/filament_TPU.json"
};
static const unsigned char f16_machine[] = {
#embed "../../presets/creality-hi/machine.json"
};
static const unsigned char f16_process_draft[] = {
#embed "../../presets/creality-hi/process_draft.json"
};
static const unsigned char f16_process_extra_draft[] = {
#embed "../../presets/creality-hi/process_extra_draft.json"
};
static const unsigned char f16_process_fine[] = {
#embed "../../presets/creality-hi/process_fine.json"
};
static const unsigned char f16_process_optimal[] = {
#embed "../../presets/creality-hi/process_optimal.json"
};
static const unsigned char f16_process_standard[] = {
#embed "../../presets/creality-hi/process_standard.json"
};
static const PresetFile files16[] = {
    {"filament_ABS.json", f16_filament_abs, sizeof f16_filament_abs},
    {"filament_ASA.json", f16_filament_asa, sizeof f16_filament_asa},
    {"filament_PETG-CF.json", f16_filament_petg_cf, sizeof f16_filament_petg_cf},
    {"filament_PETG.json", f16_filament_petg, sizeof f16_filament_petg},
    {"filament_PLA-CF.json", f16_filament_pla_cf, sizeof f16_filament_pla_cf},
    {"filament_PLA.json", f16_filament_pla, sizeof f16_filament_pla},
    {"filament_TPU.json", f16_filament_tpu, sizeof f16_filament_tpu},
    {"machine.json", f16_machine, sizeof f16_machine},
    {"process_draft.json", f16_process_draft, sizeof f16_process_draft},
    {"process_extra_draft.json", f16_process_extra_draft, sizeof f16_process_extra_draft},
    {"process_fine.json", f16_process_fine, sizeof f16_process_fine},
    {"process_optimal.json", f16_process_optimal, sizeof f16_process_optimal},
    {"process_standard.json", f16_process_standard, sizeof f16_process_standard},
};
static const unsigned char f17_filament_abs[] = {
#embed "../../presets/creality-k1/filament_ABS.json"
};
static const unsigned char f17_filament_asa[] = {
#embed "../../presets/creality-k1/filament_ASA.json"
};
static const unsigned char f17_filament_pa_cf[] = {
#embed "../../presets/creality-k1/filament_PA-CF.json"
};
static const unsigned char f17_filament_petg[] = {
#embed "../../presets/creality-k1/filament_PETG.json"
};
static const unsigned char f17_filament_pla_cf[] = {
#embed "../../presets/creality-k1/filament_PLA-CF.json"
};
static const unsigned char f17_filament_pla[] = {
#embed "../../presets/creality-k1/filament_PLA.json"
};
static const unsigned char f17_filament_tpu[] = {
#embed "../../presets/creality-k1/filament_TPU.json"
};
static const unsigned char f17_machine[] = {
#embed "../../presets/creality-k1/machine.json"
};
static const unsigned char f17_process_draft[] = {
#embed "../../presets/creality-k1/process_draft.json"
};
static const unsigned char f17_process_fine[] = {
#embed "../../presets/creality-k1/process_fine.json"
};
static const unsigned char f17_process_optimal[] = {
#embed "../../presets/creality-k1/process_optimal.json"
};
static const unsigned char f17_process_standard[] = {
#embed "../../presets/creality-k1/process_standard.json"
};
static const PresetFile files17[] = {
    {"filament_ABS.json", f17_filament_abs, sizeof f17_filament_abs},
    {"filament_ASA.json", f17_filament_asa, sizeof f17_filament_asa},
    {"filament_PA-CF.json", f17_filament_pa_cf, sizeof f17_filament_pa_cf},
    {"filament_PETG.json", f17_filament_petg, sizeof f17_filament_petg},
    {"filament_PLA-CF.json", f17_filament_pla_cf, sizeof f17_filament_pla_cf},
    {"filament_PLA.json", f17_filament_pla, sizeof f17_filament_pla},
    {"filament_TPU.json", f17_filament_tpu, sizeof f17_filament_tpu},
    {"machine.json", f17_machine, sizeof f17_machine},
    {"process_draft.json", f17_process_draft, sizeof f17_process_draft},
    {"process_fine.json", f17_process_fine, sizeof f17_process_fine},
    {"process_optimal.json", f17_process_optimal, sizeof f17_process_optimal},
    {"process_standard.json", f17_process_standard, sizeof f17_process_standard},
};
static const unsigned char f18_filament_abs[] = {
#embed "../../presets/creality-k1-max/filament_ABS.json"
};
static const unsigned char f18_filament_asa[] = {
#embed "../../presets/creality-k1-max/filament_ASA.json"
};
static const unsigned char f18_filament_pa_cf[] = {
#embed "../../presets/creality-k1-max/filament_PA-CF.json"
};
static const unsigned char f18_filament_petg[] = {
#embed "../../presets/creality-k1-max/filament_PETG.json"
};
static const unsigned char f18_filament_pla_cf[] = {
#embed "../../presets/creality-k1-max/filament_PLA-CF.json"
};
static const unsigned char f18_filament_pla[] = {
#embed "../../presets/creality-k1-max/filament_PLA.json"
};
static const unsigned char f18_filament_tpu[] = {
#embed "../../presets/creality-k1-max/filament_TPU.json"
};
static const unsigned char f18_machine[] = {
#embed "../../presets/creality-k1-max/machine.json"
};
static const unsigned char f18_process_draft[] = {
#embed "../../presets/creality-k1-max/process_draft.json"
};
static const unsigned char f18_process_fine[] = {
#embed "../../presets/creality-k1-max/process_fine.json"
};
static const unsigned char f18_process_optimal[] = {
#embed "../../presets/creality-k1-max/process_optimal.json"
};
static const unsigned char f18_process_standard[] = {
#embed "../../presets/creality-k1-max/process_standard.json"
};
static const PresetFile files18[] = {
    {"filament_ABS.json", f18_filament_abs, sizeof f18_filament_abs},
    {"filament_ASA.json", f18_filament_asa, sizeof f18_filament_asa},
    {"filament_PA-CF.json", f18_filament_pa_cf, sizeof f18_filament_pa_cf},
    {"filament_PETG.json", f18_filament_petg, sizeof f18_filament_petg},
    {"filament_PLA-CF.json", f18_filament_pla_cf, sizeof f18_filament_pla_cf},
    {"filament_PLA.json", f18_filament_pla, sizeof f18_filament_pla},
    {"filament_TPU.json", f18_filament_tpu, sizeof f18_filament_tpu},
    {"machine.json", f18_machine, sizeof f18_machine},
    {"process_draft.json", f18_process_draft, sizeof f18_process_draft},
    {"process_fine.json", f18_process_fine, sizeof f18_process_fine},
    {"process_optimal.json", f18_process_optimal, sizeof f18_process_optimal},
    {"process_standard.json", f18_process_standard, sizeof f18_process_standard},
};
static const unsigned char f19_filament_abs[] = {
#embed "../../presets/creality-k1c/filament_ABS.json"
};
static const unsigned char f19_filament_asa[] = {
#embed "../../presets/creality-k1c/filament_ASA.json"
};
static const unsigned char f19_filament_pa_cf[] = {
#embed "../../presets/creality-k1c/filament_PA-CF.json"
};
static const unsigned char f19_filament_petg_cf[] = {
#embed "../../presets/creality-k1c/filament_PETG-CF.json"
};
static const unsigned char f19_filament_petg[] = {
#embed "../../presets/creality-k1c/filament_PETG.json"
};
static const unsigned char f19_filament_pla_cf[] = {
#embed "../../presets/creality-k1c/filament_PLA-CF.json"
};
static const unsigned char f19_filament_pla[] = {
#embed "../../presets/creality-k1c/filament_PLA.json"
};
static const unsigned char f19_filament_tpu[] = {
#embed "../../presets/creality-k1c/filament_TPU.json"
};
static const unsigned char f19_machine[] = {
#embed "../../presets/creality-k1c/machine.json"
};
static const unsigned char f19_process_draft[] = {
#embed "../../presets/creality-k1c/process_draft.json"
};
static const unsigned char f19_process_fine[] = {
#embed "../../presets/creality-k1c/process_fine.json"
};
static const unsigned char f19_process_optimal[] = {
#embed "../../presets/creality-k1c/process_optimal.json"
};
static const unsigned char f19_process_standard[] = {
#embed "../../presets/creality-k1c/process_standard.json"
};
static const PresetFile files19[] = {
    {"filament_ABS.json", f19_filament_abs, sizeof f19_filament_abs},
    {"filament_ASA.json", f19_filament_asa, sizeof f19_filament_asa},
    {"filament_PA-CF.json", f19_filament_pa_cf, sizeof f19_filament_pa_cf},
    {"filament_PETG-CF.json", f19_filament_petg_cf, sizeof f19_filament_petg_cf},
    {"filament_PETG.json", f19_filament_petg, sizeof f19_filament_petg},
    {"filament_PLA-CF.json", f19_filament_pla_cf, sizeof f19_filament_pla_cf},
    {"filament_PLA.json", f19_filament_pla, sizeof f19_filament_pla},
    {"filament_TPU.json", f19_filament_tpu, sizeof f19_filament_tpu},
    {"machine.json", f19_machine, sizeof f19_machine},
    {"process_draft.json", f19_process_draft, sizeof f19_process_draft},
    {"process_fine.json", f19_process_fine, sizeof f19_process_fine},
    {"process_optimal.json", f19_process_optimal, sizeof f19_process_optimal},
    {"process_standard.json", f19_process_standard, sizeof f19_process_standard},
};
static const unsigned char f20_filament_abs[] = {
#embed "../../presets/creality-k2-plus/filament_ABS.json"
};
static const unsigned char f20_filament_asa[] = {
#embed "../../presets/creality-k2-plus/filament_ASA.json"
};
static const unsigned char f20_filament_pa_cf[] = {
#embed "../../presets/creality-k2-plus/filament_PA-CF.json"
};
static const unsigned char f20_filament_petg_cf[] = {
#embed "../../presets/creality-k2-plus/filament_PETG-CF.json"
};
static const unsigned char f20_filament_petg[] = {
#embed "../../presets/creality-k2-plus/filament_PETG.json"
};
static const unsigned char f20_filament_pla_cf[] = {
#embed "../../presets/creality-k2-plus/filament_PLA-CF.json"
};
static const unsigned char f20_filament_pla[] = {
#embed "../../presets/creality-k2-plus/filament_PLA.json"
};
static const unsigned char f20_filament_tpu[] = {
#embed "../../presets/creality-k2-plus/filament_TPU.json"
};
static const unsigned char f20_machine[] = {
#embed "../../presets/creality-k2-plus/machine.json"
};
static const unsigned char f20_process_draft[] = {
#embed "../../presets/creality-k2-plus/process_draft.json"
};
static const unsigned char f20_process_extra_draft[] = {
#embed "../../presets/creality-k2-plus/process_extra_draft.json"
};
static const unsigned char f20_process_fine[] = {
#embed "../../presets/creality-k2-plus/process_fine.json"
};
static const unsigned char f20_process_optimal[] = {
#embed "../../presets/creality-k2-plus/process_optimal.json"
};
static const unsigned char f20_process_standard[] = {
#embed "../../presets/creality-k2-plus/process_standard.json"
};
static const unsigned char f20_process_strength[] = {
#embed "../../presets/creality-k2-plus/process_strength.json"
};
static const PresetFile files20[] = {
    {"filament_ABS.json", f20_filament_abs, sizeof f20_filament_abs},
    {"filament_ASA.json", f20_filament_asa, sizeof f20_filament_asa},
    {"filament_PA-CF.json", f20_filament_pa_cf, sizeof f20_filament_pa_cf},
    {"filament_PETG-CF.json", f20_filament_petg_cf, sizeof f20_filament_petg_cf},
    {"filament_PETG.json", f20_filament_petg, sizeof f20_filament_petg},
    {"filament_PLA-CF.json", f20_filament_pla_cf, sizeof f20_filament_pla_cf},
    {"filament_PLA.json", f20_filament_pla, sizeof f20_filament_pla},
    {"filament_TPU.json", f20_filament_tpu, sizeof f20_filament_tpu},
    {"machine.json", f20_machine, sizeof f20_machine},
    {"process_draft.json", f20_process_draft, sizeof f20_process_draft},
    {"process_extra_draft.json", f20_process_extra_draft, sizeof f20_process_extra_draft},
    {"process_fine.json", f20_process_fine, sizeof f20_process_fine},
    {"process_optimal.json", f20_process_optimal, sizeof f20_process_optimal},
    {"process_standard.json", f20_process_standard, sizeof f20_process_standard},
    {"process_strength.json", f20_process_strength, sizeof f20_process_strength},
};
static const unsigned char f21_filament_abs[] = {
#embed "../../presets/creality-k2-pro/filament_ABS.json"
};
static const unsigned char f21_filament_asa[] = {
#embed "../../presets/creality-k2-pro/filament_ASA.json"
};
static const unsigned char f21_filament_pa_cf[] = {
#embed "../../presets/creality-k2-pro/filament_PA-CF.json"
};
static const unsigned char f21_filament_petg_cf[] = {
#embed "../../presets/creality-k2-pro/filament_PETG-CF.json"
};
static const unsigned char f21_filament_petg[] = {
#embed "../../presets/creality-k2-pro/filament_PETG.json"
};
static const unsigned char f21_filament_pla_cf[] = {
#embed "../../presets/creality-k2-pro/filament_PLA-CF.json"
};
static const unsigned char f21_filament_pla[] = {
#embed "../../presets/creality-k2-pro/filament_PLA.json"
};
static const unsigned char f21_filament_tpu[] = {
#embed "../../presets/creality-k2-pro/filament_TPU.json"
};
static const unsigned char f21_machine[] = {
#embed "../../presets/creality-k2-pro/machine.json"
};
static const unsigned char f21_process_draft[] = {
#embed "../../presets/creality-k2-pro/process_draft.json"
};
static const unsigned char f21_process_extra_draft[] = {
#embed "../../presets/creality-k2-pro/process_extra_draft.json"
};
static const unsigned char f21_process_fine[] = {
#embed "../../presets/creality-k2-pro/process_fine.json"
};
static const unsigned char f21_process_optimal[] = {
#embed "../../presets/creality-k2-pro/process_optimal.json"
};
static const unsigned char f21_process_standard[] = {
#embed "../../presets/creality-k2-pro/process_standard.json"
};
static const PresetFile files21[] = {
    {"filament_ABS.json", f21_filament_abs, sizeof f21_filament_abs},
    {"filament_ASA.json", f21_filament_asa, sizeof f21_filament_asa},
    {"filament_PA-CF.json", f21_filament_pa_cf, sizeof f21_filament_pa_cf},
    {"filament_PETG-CF.json", f21_filament_petg_cf, sizeof f21_filament_petg_cf},
    {"filament_PETG.json", f21_filament_petg, sizeof f21_filament_petg},
    {"filament_PLA-CF.json", f21_filament_pla_cf, sizeof f21_filament_pla_cf},
    {"filament_PLA.json", f21_filament_pla, sizeof f21_filament_pla},
    {"filament_TPU.json", f21_filament_tpu, sizeof f21_filament_tpu},
    {"machine.json", f21_machine, sizeof f21_machine},
    {"process_draft.json", f21_process_draft, sizeof f21_process_draft},
    {"process_extra_draft.json", f21_process_extra_draft, sizeof f21_process_extra_draft},
    {"process_fine.json", f21_process_fine, sizeof f21_process_fine},
    {"process_optimal.json", f21_process_optimal, sizeof f21_process_optimal},
    {"process_standard.json", f21_process_standard, sizeof f21_process_standard},
};
static const unsigned char f22_filament_abs[] = {
#embed "../../presets/elegoo-cc/filament_ABS.json"
};
static const unsigned char f22_filament_asa[] = {
#embed "../../presets/elegoo-cc/filament_ASA.json"
};
static const unsigned char f22_filament_pa_cf[] = {
#embed "../../presets/elegoo-cc/filament_PA-CF.json"
};
static const unsigned char f22_filament_petg_cf[] = {
#embed "../../presets/elegoo-cc/filament_PETG-CF.json"
};
static const unsigned char f22_filament_petg[] = {
#embed "../../presets/elegoo-cc/filament_PETG.json"
};
static const unsigned char f22_filament_pla_cf[] = {
#embed "../../presets/elegoo-cc/filament_PLA-CF.json"
};
static const unsigned char f22_filament_pla[] = {
#embed "../../presets/elegoo-cc/filament_PLA.json"
};
static const unsigned char f22_filament_tpu[] = {
#embed "../../presets/elegoo-cc/filament_TPU.json"
};
static const unsigned char f22_machine[] = {
#embed "../../presets/elegoo-cc/machine.json"
};
static const unsigned char f22_process_draft[] = {
#embed "../../presets/elegoo-cc/process_draft.json"
};
static const unsigned char f22_process_extra_draft[] = {
#embed "../../presets/elegoo-cc/process_extra_draft.json"
};
static const unsigned char f22_process_fine[] = {
#embed "../../presets/elegoo-cc/process_fine.json"
};
static const unsigned char f22_process_optimal[] = {
#embed "../../presets/elegoo-cc/process_optimal.json"
};
static const unsigned char f22_process_standard[] = {
#embed "../../presets/elegoo-cc/process_standard.json"
};
static const unsigned char f22_process_strength[] = {
#embed "../../presets/elegoo-cc/process_strength.json"
};
static const PresetFile files22[] = {
    {"filament_ABS.json", f22_filament_abs, sizeof f22_filament_abs},
    {"filament_ASA.json", f22_filament_asa, sizeof f22_filament_asa},
    {"filament_PA-CF.json", f22_filament_pa_cf, sizeof f22_filament_pa_cf},
    {"filament_PETG-CF.json", f22_filament_petg_cf, sizeof f22_filament_petg_cf},
    {"filament_PETG.json", f22_filament_petg, sizeof f22_filament_petg},
    {"filament_PLA-CF.json", f22_filament_pla_cf, sizeof f22_filament_pla_cf},
    {"filament_PLA.json", f22_filament_pla, sizeof f22_filament_pla},
    {"filament_TPU.json", f22_filament_tpu, sizeof f22_filament_tpu},
    {"machine.json", f22_machine, sizeof f22_machine},
    {"process_draft.json", f22_process_draft, sizeof f22_process_draft},
    {"process_extra_draft.json", f22_process_extra_draft, sizeof f22_process_extra_draft},
    {"process_fine.json", f22_process_fine, sizeof f22_process_fine},
    {"process_optimal.json", f22_process_optimal, sizeof f22_process_optimal},
    {"process_standard.json", f22_process_standard, sizeof f22_process_standard},
    {"process_strength.json", f22_process_strength, sizeof f22_process_strength},
};
static const unsigned char f23_filament_abs[] = {
#embed "../../presets/elegoo-cc2/filament_ABS.json"
};
static const unsigned char f23_filament_asa[] = {
#embed "../../presets/elegoo-cc2/filament_ASA.json"
};
static const unsigned char f23_filament_pa_cf[] = {
#embed "../../presets/elegoo-cc2/filament_PA-CF.json"
};
static const unsigned char f23_filament_petg_cf[] = {
#embed "../../presets/elegoo-cc2/filament_PETG-CF.json"
};
static const unsigned char f23_filament_petg[] = {
#embed "../../presets/elegoo-cc2/filament_PETG.json"
};
static const unsigned char f23_filament_pla_cf[] = {
#embed "../../presets/elegoo-cc2/filament_PLA-CF.json"
};
static const unsigned char f23_filament_pla[] = {
#embed "../../presets/elegoo-cc2/filament_PLA.json"
};
static const unsigned char f23_filament_tpu[] = {
#embed "../../presets/elegoo-cc2/filament_TPU.json"
};
static const unsigned char f23_machine[] = {
#embed "../../presets/elegoo-cc2/machine.json"
};
static const unsigned char f23_process_draft[] = {
#embed "../../presets/elegoo-cc2/process_draft.json"
};
static const unsigned char f23_process_extra_draft[] = {
#embed "../../presets/elegoo-cc2/process_extra_draft.json"
};
static const unsigned char f23_process_fine[] = {
#embed "../../presets/elegoo-cc2/process_fine.json"
};
static const unsigned char f23_process_optimal[] = {
#embed "../../presets/elegoo-cc2/process_optimal.json"
};
static const unsigned char f23_process_standard[] = {
#embed "../../presets/elegoo-cc2/process_standard.json"
};
static const unsigned char f23_process_strength[] = {
#embed "../../presets/elegoo-cc2/process_strength.json"
};
static const PresetFile files23[] = {
    {"filament_ABS.json", f23_filament_abs, sizeof f23_filament_abs},
    {"filament_ASA.json", f23_filament_asa, sizeof f23_filament_asa},
    {"filament_PA-CF.json", f23_filament_pa_cf, sizeof f23_filament_pa_cf},
    {"filament_PETG-CF.json", f23_filament_petg_cf, sizeof f23_filament_petg_cf},
    {"filament_PETG.json", f23_filament_petg, sizeof f23_filament_petg},
    {"filament_PLA-CF.json", f23_filament_pla_cf, sizeof f23_filament_pla_cf},
    {"filament_PLA.json", f23_filament_pla, sizeof f23_filament_pla},
    {"filament_TPU.json", f23_filament_tpu, sizeof f23_filament_tpu},
    {"machine.json", f23_machine, sizeof f23_machine},
    {"process_draft.json", f23_process_draft, sizeof f23_process_draft},
    {"process_extra_draft.json", f23_process_extra_draft, sizeof f23_process_extra_draft},
    {"process_fine.json", f23_process_fine, sizeof f23_process_fine},
    {"process_optimal.json", f23_process_optimal, sizeof f23_process_optimal},
    {"process_standard.json", f23_process_standard, sizeof f23_process_standard},
    {"process_strength.json", f23_process_strength, sizeof f23_process_strength},
};
static const unsigned char f24_filament_abs[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_ABS.json"
};
static const unsigned char f24_filament_asa[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_ASA.json"
};
static const unsigned char f24_filament_petg_cf[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_PETG-CF.json"
};
static const unsigned char f24_filament_petg[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_PETG.json"
};
static const unsigned char f24_filament_pla_cf[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_PLA-CF.json"
};
static const unsigned char f24_filament_pla[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_PLA.json"
};
static const unsigned char f24_filament_tpu[] = {
#embed "../../presets/elegoo-neptune3-pro/filament_TPU.json"
};
static const unsigned char f24_machine[] = {
#embed "../../presets/elegoo-neptune3-pro/machine.json"
};
static const unsigned char f24_process_draft[] = {
#embed "../../presets/elegoo-neptune3-pro/process_draft.json"
};
static const unsigned char f24_process_extra_draft[] = {
#embed "../../presets/elegoo-neptune3-pro/process_extra_draft.json"
};
static const unsigned char f24_process_fine[] = {
#embed "../../presets/elegoo-neptune3-pro/process_fine.json"
};
static const unsigned char f24_process_optimal[] = {
#embed "../../presets/elegoo-neptune3-pro/process_optimal.json"
};
static const unsigned char f24_process_standard[] = {
#embed "../../presets/elegoo-neptune3-pro/process_standard.json"
};
static const unsigned char f24_process_strength[] = {
#embed "../../presets/elegoo-neptune3-pro/process_strength.json"
};
static const PresetFile files24[] = {
    {"filament_ABS.json", f24_filament_abs, sizeof f24_filament_abs},
    {"filament_ASA.json", f24_filament_asa, sizeof f24_filament_asa},
    {"filament_PETG-CF.json", f24_filament_petg_cf, sizeof f24_filament_petg_cf},
    {"filament_PETG.json", f24_filament_petg, sizeof f24_filament_petg},
    {"filament_PLA-CF.json", f24_filament_pla_cf, sizeof f24_filament_pla_cf},
    {"filament_PLA.json", f24_filament_pla, sizeof f24_filament_pla},
    {"filament_TPU.json", f24_filament_tpu, sizeof f24_filament_tpu},
    {"machine.json", f24_machine, sizeof f24_machine},
    {"process_draft.json", f24_process_draft, sizeof f24_process_draft},
    {"process_extra_draft.json", f24_process_extra_draft, sizeof f24_process_extra_draft},
    {"process_fine.json", f24_process_fine, sizeof f24_process_fine},
    {"process_optimal.json", f24_process_optimal, sizeof f24_process_optimal},
    {"process_standard.json", f24_process_standard, sizeof f24_process_standard},
    {"process_strength.json", f24_process_strength, sizeof f24_process_strength},
};
static const unsigned char f25_filament_abs[] = {
#embed "../../presets/elegoo-neptune4-max/filament_ABS.json"
};
static const unsigned char f25_filament_asa[] = {
#embed "../../presets/elegoo-neptune4-max/filament_ASA.json"
};
static const unsigned char f25_filament_petg_cf[] = {
#embed "../../presets/elegoo-neptune4-max/filament_PETG-CF.json"
};
static const unsigned char f25_filament_petg[] = {
#embed "../../presets/elegoo-neptune4-max/filament_PETG.json"
};
static const unsigned char f25_filament_pla_cf[] = {
#embed "../../presets/elegoo-neptune4-max/filament_PLA-CF.json"
};
static const unsigned char f25_filament_pla[] = {
#embed "../../presets/elegoo-neptune4-max/filament_PLA.json"
};
static const unsigned char f25_filament_tpu[] = {
#embed "../../presets/elegoo-neptune4-max/filament_TPU.json"
};
static const unsigned char f25_machine[] = {
#embed "../../presets/elegoo-neptune4-max/machine.json"
};
static const unsigned char f25_process_draft[] = {
#embed "../../presets/elegoo-neptune4-max/process_draft.json"
};
static const unsigned char f25_process_extra_draft[] = {
#embed "../../presets/elegoo-neptune4-max/process_extra_draft.json"
};
static const unsigned char f25_process_fine[] = {
#embed "../../presets/elegoo-neptune4-max/process_fine.json"
};
static const unsigned char f25_process_optimal[] = {
#embed "../../presets/elegoo-neptune4-max/process_optimal.json"
};
static const unsigned char f25_process_standard[] = {
#embed "../../presets/elegoo-neptune4-max/process_standard.json"
};
static const unsigned char f25_process_strength[] = {
#embed "../../presets/elegoo-neptune4-max/process_strength.json"
};
static const PresetFile files25[] = {
    {"filament_ABS.json", f25_filament_abs, sizeof f25_filament_abs},
    {"filament_ASA.json", f25_filament_asa, sizeof f25_filament_asa},
    {"filament_PETG-CF.json", f25_filament_petg_cf, sizeof f25_filament_petg_cf},
    {"filament_PETG.json", f25_filament_petg, sizeof f25_filament_petg},
    {"filament_PLA-CF.json", f25_filament_pla_cf, sizeof f25_filament_pla_cf},
    {"filament_PLA.json", f25_filament_pla, sizeof f25_filament_pla},
    {"filament_TPU.json", f25_filament_tpu, sizeof f25_filament_tpu},
    {"machine.json", f25_machine, sizeof f25_machine},
    {"process_draft.json", f25_process_draft, sizeof f25_process_draft},
    {"process_extra_draft.json", f25_process_extra_draft, sizeof f25_process_extra_draft},
    {"process_fine.json", f25_process_fine, sizeof f25_process_fine},
    {"process_optimal.json", f25_process_optimal, sizeof f25_process_optimal},
    {"process_standard.json", f25_process_standard, sizeof f25_process_standard},
    {"process_strength.json", f25_process_strength, sizeof f25_process_strength},
};
static const unsigned char f26_filament_abs[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_ABS.json"
};
static const unsigned char f26_filament_asa[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_ASA.json"
};
static const unsigned char f26_filament_petg_cf[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_PETG-CF.json"
};
static const unsigned char f26_filament_petg[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_PETG.json"
};
static const unsigned char f26_filament_pla_cf[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_PLA-CF.json"
};
static const unsigned char f26_filament_pla[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_PLA.json"
};
static const unsigned char f26_filament_tpu[] = {
#embed "../../presets/elegoo-neptune4-pro/filament_TPU.json"
};
static const unsigned char f26_machine[] = {
#embed "../../presets/elegoo-neptune4-pro/machine.json"
};
static const unsigned char f26_process_draft[] = {
#embed "../../presets/elegoo-neptune4-pro/process_draft.json"
};
static const unsigned char f26_process_extra_draft[] = {
#embed "../../presets/elegoo-neptune4-pro/process_extra_draft.json"
};
static const unsigned char f26_process_fine[] = {
#embed "../../presets/elegoo-neptune4-pro/process_fine.json"
};
static const unsigned char f26_process_optimal[] = {
#embed "../../presets/elegoo-neptune4-pro/process_optimal.json"
};
static const unsigned char f26_process_standard[] = {
#embed "../../presets/elegoo-neptune4-pro/process_standard.json"
};
static const unsigned char f26_process_strength[] = {
#embed "../../presets/elegoo-neptune4-pro/process_strength.json"
};
static const PresetFile files26[] = {
    {"filament_ABS.json", f26_filament_abs, sizeof f26_filament_abs},
    {"filament_ASA.json", f26_filament_asa, sizeof f26_filament_asa},
    {"filament_PETG-CF.json", f26_filament_petg_cf, sizeof f26_filament_petg_cf},
    {"filament_PETG.json", f26_filament_petg, sizeof f26_filament_petg},
    {"filament_PLA-CF.json", f26_filament_pla_cf, sizeof f26_filament_pla_cf},
    {"filament_PLA.json", f26_filament_pla, sizeof f26_filament_pla},
    {"filament_TPU.json", f26_filament_tpu, sizeof f26_filament_tpu},
    {"machine.json", f26_machine, sizeof f26_machine},
    {"process_draft.json", f26_process_draft, sizeof f26_process_draft},
    {"process_extra_draft.json", f26_process_extra_draft, sizeof f26_process_extra_draft},
    {"process_fine.json", f26_process_fine, sizeof f26_process_fine},
    {"process_optimal.json", f26_process_optimal, sizeof f26_process_optimal},
    {"process_standard.json", f26_process_standard, sizeof f26_process_standard},
    {"process_strength.json", f26_process_strength, sizeof f26_process_strength},
};
static const unsigned char f27_filament_abs[] = {
#embed "../../presets/flashforge-ad5m/filament_ABS.json"
};
static const unsigned char f27_filament_asa[] = {
#embed "../../presets/flashforge-ad5m/filament_ASA.json"
};
static const unsigned char f27_filament_pa_cf[] = {
#embed "../../presets/flashforge-ad5m/filament_PA-CF.json"
};
static const unsigned char f27_filament_petg_cf[] = {
#embed "../../presets/flashforge-ad5m/filament_PETG-CF.json"
};
static const unsigned char f27_filament_petg[] = {
#embed "../../presets/flashforge-ad5m/filament_PETG.json"
};
static const unsigned char f27_filament_pla_cf[] = {
#embed "../../presets/flashforge-ad5m/filament_PLA-CF.json"
};
static const unsigned char f27_filament_pla[] = {
#embed "../../presets/flashforge-ad5m/filament_PLA.json"
};
static const unsigned char f27_filament_tpu[] = {
#embed "../../presets/flashforge-ad5m/filament_TPU.json"
};
static const unsigned char f27_machine[] = {
#embed "../../presets/flashforge-ad5m/machine.json"
};
static const unsigned char f27_process_draft[] = {
#embed "../../presets/flashforge-ad5m/process_draft.json"
};
static const unsigned char f27_process_fine[] = {
#embed "../../presets/flashforge-ad5m/process_fine.json"
};
static const unsigned char f27_process_standard[] = {
#embed "../../presets/flashforge-ad5m/process_standard.json"
};
static const PresetFile files27[] = {
    {"filament_ABS.json", f27_filament_abs, sizeof f27_filament_abs},
    {"filament_ASA.json", f27_filament_asa, sizeof f27_filament_asa},
    {"filament_PA-CF.json", f27_filament_pa_cf, sizeof f27_filament_pa_cf},
    {"filament_PETG-CF.json", f27_filament_petg_cf, sizeof f27_filament_petg_cf},
    {"filament_PETG.json", f27_filament_petg, sizeof f27_filament_petg},
    {"filament_PLA-CF.json", f27_filament_pla_cf, sizeof f27_filament_pla_cf},
    {"filament_PLA.json", f27_filament_pla, sizeof f27_filament_pla},
    {"filament_TPU.json", f27_filament_tpu, sizeof f27_filament_tpu},
    {"machine.json", f27_machine, sizeof f27_machine},
    {"process_draft.json", f27_process_draft, sizeof f27_process_draft},
    {"process_fine.json", f27_process_fine, sizeof f27_process_fine},
    {"process_standard.json", f27_process_standard, sizeof f27_process_standard},
};
static const unsigned char f28_filament_abs[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_ABS.json"
};
static const unsigned char f28_filament_asa[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_ASA.json"
};
static const unsigned char f28_filament_pa_cf[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_PA-CF.json"
};
static const unsigned char f28_filament_petg_cf[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_PETG-CF.json"
};
static const unsigned char f28_filament_petg[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_PETG.json"
};
static const unsigned char f28_filament_pla_cf[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_PLA-CF.json"
};
static const unsigned char f28_filament_pla[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_PLA.json"
};
static const unsigned char f28_filament_tpu[] = {
#embed "../../presets/flashforge-ad5m-pro/filament_TPU.json"
};
static const unsigned char f28_machine[] = {
#embed "../../presets/flashforge-ad5m-pro/machine.json"
};
static const unsigned char f28_process_draft[] = {
#embed "../../presets/flashforge-ad5m-pro/process_draft.json"
};
static const unsigned char f28_process_fine[] = {
#embed "../../presets/flashforge-ad5m-pro/process_fine.json"
};
static const unsigned char f28_process_standard[] = {
#embed "../../presets/flashforge-ad5m-pro/process_standard.json"
};
static const PresetFile files28[] = {
    {"filament_ABS.json", f28_filament_abs, sizeof f28_filament_abs},
    {"filament_ASA.json", f28_filament_asa, sizeof f28_filament_asa},
    {"filament_PA-CF.json", f28_filament_pa_cf, sizeof f28_filament_pa_cf},
    {"filament_PETG-CF.json", f28_filament_petg_cf, sizeof f28_filament_petg_cf},
    {"filament_PETG.json", f28_filament_petg, sizeof f28_filament_petg},
    {"filament_PLA-CF.json", f28_filament_pla_cf, sizeof f28_filament_pla_cf},
    {"filament_PLA.json", f28_filament_pla, sizeof f28_filament_pla},
    {"filament_TPU.json", f28_filament_tpu, sizeof f28_filament_tpu},
    {"machine.json", f28_machine, sizeof f28_machine},
    {"process_draft.json", f28_process_draft, sizeof f28_process_draft},
    {"process_fine.json", f28_process_fine, sizeof f28_process_fine},
    {"process_standard.json", f28_process_standard, sizeof f28_process_standard},
};
static const unsigned char f29_filament_abs[] = {
#embed "../../presets/flashforge-ad5x/filament_ABS.json"
};
static const unsigned char f29_filament_asa[] = {
#embed "../../presets/flashforge-ad5x/filament_ASA.json"
};
static const unsigned char f29_filament_pa_cf[] = {
#embed "../../presets/flashforge-ad5x/filament_PA-CF.json"
};
static const unsigned char f29_filament_petg_cf[] = {
#embed "../../presets/flashforge-ad5x/filament_PETG-CF.json"
};
static const unsigned char f29_filament_petg[] = {
#embed "../../presets/flashforge-ad5x/filament_PETG.json"
};
static const unsigned char f29_filament_pla_cf[] = {
#embed "../../presets/flashforge-ad5x/filament_PLA-CF.json"
};
static const unsigned char f29_filament_pla[] = {
#embed "../../presets/flashforge-ad5x/filament_PLA.json"
};
static const unsigned char f29_filament_tpu[] = {
#embed "../../presets/flashforge-ad5x/filament_TPU.json"
};
static const unsigned char f29_machine[] = {
#embed "../../presets/flashforge-ad5x/machine.json"
};
static const unsigned char f29_process_draft[] = {
#embed "../../presets/flashforge-ad5x/process_draft.json"
};
static const unsigned char f29_process_optimal[] = {
#embed "../../presets/flashforge-ad5x/process_optimal.json"
};
static const unsigned char f29_process_standard[] = {
#embed "../../presets/flashforge-ad5x/process_standard.json"
};
static const PresetFile files29[] = {
    {"filament_ABS.json", f29_filament_abs, sizeof f29_filament_abs},
    {"filament_ASA.json", f29_filament_asa, sizeof f29_filament_asa},
    {"filament_PA-CF.json", f29_filament_pa_cf, sizeof f29_filament_pa_cf},
    {"filament_PETG-CF.json", f29_filament_petg_cf, sizeof f29_filament_petg_cf},
    {"filament_PETG.json", f29_filament_petg, sizeof f29_filament_petg},
    {"filament_PLA-CF.json", f29_filament_pla_cf, sizeof f29_filament_pla_cf},
    {"filament_PLA.json", f29_filament_pla, sizeof f29_filament_pla},
    {"filament_TPU.json", f29_filament_tpu, sizeof f29_filament_tpu},
    {"machine.json", f29_machine, sizeof f29_machine},
    {"process_draft.json", f29_process_draft, sizeof f29_process_draft},
    {"process_optimal.json", f29_process_optimal, sizeof f29_process_optimal},
    {"process_standard.json", f29_process_standard, sizeof f29_process_standard},
};
static const unsigned char f30_filament_abs[] = {
#embed "../../presets/prusa-core-one/filament_ABS.json"
};
static const unsigned char f30_filament_asa[] = {
#embed "../../presets/prusa-core-one/filament_ASA.json"
};
static const unsigned char f30_filament_petg[] = {
#embed "../../presets/prusa-core-one/filament_PETG.json"
};
static const unsigned char f30_filament_pla[] = {
#embed "../../presets/prusa-core-one/filament_PLA.json"
};
static const unsigned char f30_filament_tpu[] = {
#embed "../../presets/prusa-core-one/filament_TPU.json"
};
static const unsigned char f30_machine[] = {
#embed "../../presets/prusa-core-one/machine.json"
};
static const unsigned char f30_process_fine[] = {
#embed "../../presets/prusa-core-one/process_fine.json"
};
static const unsigned char f30_process_optimal[] = {
#embed "../../presets/prusa-core-one/process_optimal.json"
};
static const unsigned char f30_process_standard[] = {
#embed "../../presets/prusa-core-one/process_standard.json"
};
static const unsigned char f30_process_strength[] = {
#embed "../../presets/prusa-core-one/process_strength.json"
};
static const PresetFile files30[] = {
    {"filament_ABS.json", f30_filament_abs, sizeof f30_filament_abs},
    {"filament_ASA.json", f30_filament_asa, sizeof f30_filament_asa},
    {"filament_PETG.json", f30_filament_petg, sizeof f30_filament_petg},
    {"filament_PLA.json", f30_filament_pla, sizeof f30_filament_pla},
    {"filament_TPU.json", f30_filament_tpu, sizeof f30_filament_tpu},
    {"machine.json", f30_machine, sizeof f30_machine},
    {"process_fine.json", f30_process_fine, sizeof f30_process_fine},
    {"process_optimal.json", f30_process_optimal, sizeof f30_process_optimal},
    {"process_standard.json", f30_process_standard, sizeof f30_process_standard},
    {"process_strength.json", f30_process_strength, sizeof f30_process_strength},
};
static const unsigned char f31_filament_abs[] = {
#embed "../../presets/prusa-core-one-l/filament_ABS.json"
};
static const unsigned char f31_filament_asa[] = {
#embed "../../presets/prusa-core-one-l/filament_ASA.json"
};
static const unsigned char f31_filament_petg[] = {
#embed "../../presets/prusa-core-one-l/filament_PETG.json"
};
static const unsigned char f31_filament_pla[] = {
#embed "../../presets/prusa-core-one-l/filament_PLA.json"
};
static const unsigned char f31_filament_tpu[] = {
#embed "../../presets/prusa-core-one-l/filament_TPU.json"
};
static const unsigned char f31_machine[] = {
#embed "../../presets/prusa-core-one-l/machine.json"
};
static const unsigned char f31_process_fine[] = {
#embed "../../presets/prusa-core-one-l/process_fine.json"
};
static const unsigned char f31_process_optimal[] = {
#embed "../../presets/prusa-core-one-l/process_optimal.json"
};
static const unsigned char f31_process_standard[] = {
#embed "../../presets/prusa-core-one-l/process_standard.json"
};
static const unsigned char f31_process_strength[] = {
#embed "../../presets/prusa-core-one-l/process_strength.json"
};
static const PresetFile files31[] = {
    {"filament_ABS.json", f31_filament_abs, sizeof f31_filament_abs},
    {"filament_ASA.json", f31_filament_asa, sizeof f31_filament_asa},
    {"filament_PETG.json", f31_filament_petg, sizeof f31_filament_petg},
    {"filament_PLA.json", f31_filament_pla, sizeof f31_filament_pla},
    {"filament_TPU.json", f31_filament_tpu, sizeof f31_filament_tpu},
    {"machine.json", f31_machine, sizeof f31_machine},
    {"process_fine.json", f31_process_fine, sizeof f31_process_fine},
    {"process_optimal.json", f31_process_optimal, sizeof f31_process_optimal},
    {"process_standard.json", f31_process_standard, sizeof f31_process_standard},
    {"process_strength.json", f31_process_strength, sizeof f31_process_strength},
};
static const unsigned char f32_filament_abs[] = {
#embed "../../presets/prusa-mini/filament_ABS.json"
};
static const unsigned char f32_filament_asa[] = {
#embed "../../presets/prusa-mini/filament_ASA.json"
};
static const unsigned char f32_filament_pa_cf[] = {
#embed "../../presets/prusa-mini/filament_PA-CF.json"
};
static const unsigned char f32_filament_petg[] = {
#embed "../../presets/prusa-mini/filament_PETG.json"
};
static const unsigned char f32_filament_pla_cf[] = {
#embed "../../presets/prusa-mini/filament_PLA-CF.json"
};
static const unsigned char f32_filament_pla[] = {
#embed "../../presets/prusa-mini/filament_PLA.json"
};
static const unsigned char f32_filament_tpu[] = {
#embed "../../presets/prusa-mini/filament_TPU.json"
};
static const unsigned char f32_machine[] = {
#embed "../../presets/prusa-mini/machine.json"
};
static const unsigned char f32_process_fine[] = {
#embed "../../presets/prusa-mini/process_fine.json"
};
static const unsigned char f32_process_optimal[] = {
#embed "../../presets/prusa-mini/process_optimal.json"
};
static const unsigned char f32_process_standard[] = {
#embed "../../presets/prusa-mini/process_standard.json"
};
static const PresetFile files32[] = {
    {"filament_ABS.json", f32_filament_abs, sizeof f32_filament_abs},
    {"filament_ASA.json", f32_filament_asa, sizeof f32_filament_asa},
    {"filament_PA-CF.json", f32_filament_pa_cf, sizeof f32_filament_pa_cf},
    {"filament_PETG.json", f32_filament_petg, sizeof f32_filament_petg},
    {"filament_PLA-CF.json", f32_filament_pla_cf, sizeof f32_filament_pla_cf},
    {"filament_PLA.json", f32_filament_pla, sizeof f32_filament_pla},
    {"filament_TPU.json", f32_filament_tpu, sizeof f32_filament_tpu},
    {"machine.json", f32_machine, sizeof f32_machine},
    {"process_fine.json", f32_process_fine, sizeof f32_process_fine},
    {"process_optimal.json", f32_process_optimal, sizeof f32_process_optimal},
    {"process_standard.json", f32_process_standard, sizeof f32_process_standard},
};
static const unsigned char f33_filament_abs[] = {
#embed "../../presets/prusa-mk3.5/filament_ABS.json"
};
static const unsigned char f33_filament_asa[] = {
#embed "../../presets/prusa-mk3.5/filament_ASA.json"
};
static const unsigned char f33_filament_pa_cf[] = {
#embed "../../presets/prusa-mk3.5/filament_PA-CF.json"
};
static const unsigned char f33_filament_petg[] = {
#embed "../../presets/prusa-mk3.5/filament_PETG.json"
};
static const unsigned char f33_filament_pla_cf[] = {
#embed "../../presets/prusa-mk3.5/filament_PLA-CF.json"
};
static const unsigned char f33_filament_pla[] = {
#embed "../../presets/prusa-mk3.5/filament_PLA.json"
};
static const unsigned char f33_filament_tpu[] = {
#embed "../../presets/prusa-mk3.5/filament_TPU.json"
};
static const unsigned char f33_machine[] = {
#embed "../../presets/prusa-mk3.5/machine.json"
};
static const unsigned char f33_process_fine[] = {
#embed "../../presets/prusa-mk3.5/process_fine.json"
};
static const unsigned char f33_process_optimal[] = {
#embed "../../presets/prusa-mk3.5/process_optimal.json"
};
static const unsigned char f33_process_standard[] = {
#embed "../../presets/prusa-mk3.5/process_standard.json"
};
static const PresetFile files33[] = {
    {"filament_ABS.json", f33_filament_abs, sizeof f33_filament_abs},
    {"filament_ASA.json", f33_filament_asa, sizeof f33_filament_asa},
    {"filament_PA-CF.json", f33_filament_pa_cf, sizeof f33_filament_pa_cf},
    {"filament_PETG.json", f33_filament_petg, sizeof f33_filament_petg},
    {"filament_PLA-CF.json", f33_filament_pla_cf, sizeof f33_filament_pla_cf},
    {"filament_PLA.json", f33_filament_pla, sizeof f33_filament_pla},
    {"filament_TPU.json", f33_filament_tpu, sizeof f33_filament_tpu},
    {"machine.json", f33_machine, sizeof f33_machine},
    {"process_fine.json", f33_process_fine, sizeof f33_process_fine},
    {"process_optimal.json", f33_process_optimal, sizeof f33_process_optimal},
    {"process_standard.json", f33_process_standard, sizeof f33_process_standard},
};
static const unsigned char f34_filament_abs[] = {
#embed "../../presets/prusa-mk3s/filament_ABS.json"
};
static const unsigned char f34_filament_asa[] = {
#embed "../../presets/prusa-mk3s/filament_ASA.json"
};
static const unsigned char f34_filament_pa_cf[] = {
#embed "../../presets/prusa-mk3s/filament_PA-CF.json"
};
static const unsigned char f34_filament_petg[] = {
#embed "../../presets/prusa-mk3s/filament_PETG.json"
};
static const unsigned char f34_filament_pla_cf[] = {
#embed "../../presets/prusa-mk3s/filament_PLA-CF.json"
};
static const unsigned char f34_filament_pla[] = {
#embed "../../presets/prusa-mk3s/filament_PLA.json"
};
static const unsigned char f34_filament_tpu[] = {
#embed "../../presets/prusa-mk3s/filament_TPU.json"
};
static const unsigned char f34_machine[] = {
#embed "../../presets/prusa-mk3s/machine.json"
};
static const unsigned char f34_process_extra_draft[] = {
#embed "../../presets/prusa-mk3s/process_extra_draft.json"
};
static const unsigned char f34_process_fine[] = {
#embed "../../presets/prusa-mk3s/process_fine.json"
};
static const unsigned char f34_process_optimal[] = {
#embed "../../presets/prusa-mk3s/process_optimal.json"
};
static const unsigned char f34_process_standard[] = {
#embed "../../presets/prusa-mk3s/process_standard.json"
};
static const PresetFile files34[] = {
    {"filament_ABS.json", f34_filament_abs, sizeof f34_filament_abs},
    {"filament_ASA.json", f34_filament_asa, sizeof f34_filament_asa},
    {"filament_PA-CF.json", f34_filament_pa_cf, sizeof f34_filament_pa_cf},
    {"filament_PETG.json", f34_filament_petg, sizeof f34_filament_petg},
    {"filament_PLA-CF.json", f34_filament_pla_cf, sizeof f34_filament_pla_cf},
    {"filament_PLA.json", f34_filament_pla, sizeof f34_filament_pla},
    {"filament_TPU.json", f34_filament_tpu, sizeof f34_filament_tpu},
    {"machine.json", f34_machine, sizeof f34_machine},
    {"process_extra_draft.json", f34_process_extra_draft, sizeof f34_process_extra_draft},
    {"process_fine.json", f34_process_fine, sizeof f34_process_fine},
    {"process_optimal.json", f34_process_optimal, sizeof f34_process_optimal},
    {"process_standard.json", f34_process_standard, sizeof f34_process_standard},
};
static const unsigned char f35_filament_abs[] = {
#embed "../../presets/prusa-mk4/filament_ABS.json"
};
static const unsigned char f35_filament_asa[] = {
#embed "../../presets/prusa-mk4/filament_ASA.json"
};
static const unsigned char f35_filament_pa_cf[] = {
#embed "../../presets/prusa-mk4/filament_PA-CF.json"
};
static const unsigned char f35_filament_petg[] = {
#embed "../../presets/prusa-mk4/filament_PETG.json"
};
static const unsigned char f35_filament_pla_cf[] = {
#embed "../../presets/prusa-mk4/filament_PLA-CF.json"
};
static const unsigned char f35_filament_pla[] = {
#embed "../../presets/prusa-mk4/filament_PLA.json"
};
static const unsigned char f35_filament_tpu[] = {
#embed "../../presets/prusa-mk4/filament_TPU.json"
};
static const unsigned char f35_machine[] = {
#embed "../../presets/prusa-mk4/machine.json"
};
static const unsigned char f35_process_draft[] = {
#embed "../../presets/prusa-mk4/process_draft.json"
};
static const unsigned char f35_process_extra_draft[] = {
#embed "../../presets/prusa-mk4/process_extra_draft.json"
};
static const unsigned char f35_process_fine[] = {
#embed "../../presets/prusa-mk4/process_fine.json"
};
static const unsigned char f35_process_optimal[] = {
#embed "../../presets/prusa-mk4/process_optimal.json"
};
static const unsigned char f35_process_standard[] = {
#embed "../../presets/prusa-mk4/process_standard.json"
};
static const PresetFile files35[] = {
    {"filament_ABS.json", f35_filament_abs, sizeof f35_filament_abs},
    {"filament_ASA.json", f35_filament_asa, sizeof f35_filament_asa},
    {"filament_PA-CF.json", f35_filament_pa_cf, sizeof f35_filament_pa_cf},
    {"filament_PETG.json", f35_filament_petg, sizeof f35_filament_petg},
    {"filament_PLA-CF.json", f35_filament_pla_cf, sizeof f35_filament_pla_cf},
    {"filament_PLA.json", f35_filament_pla, sizeof f35_filament_pla},
    {"filament_TPU.json", f35_filament_tpu, sizeof f35_filament_tpu},
    {"machine.json", f35_machine, sizeof f35_machine},
    {"process_draft.json", f35_process_draft, sizeof f35_process_draft},
    {"process_extra_draft.json", f35_process_extra_draft, sizeof f35_process_extra_draft},
    {"process_fine.json", f35_process_fine, sizeof f35_process_fine},
    {"process_optimal.json", f35_process_optimal, sizeof f35_process_optimal},
    {"process_standard.json", f35_process_standard, sizeof f35_process_standard},
};
static const unsigned char f36_filament_abs[] = {
#embed "../../presets/prusa-mk4s/filament_ABS.json"
};
static const unsigned char f36_filament_asa[] = {
#embed "../../presets/prusa-mk4s/filament_ASA.json"
};
static const unsigned char f36_filament_petg[] = {
#embed "../../presets/prusa-mk4s/filament_PETG.json"
};
static const unsigned char f36_filament_pla[] = {
#embed "../../presets/prusa-mk4s/filament_PLA.json"
};
static const unsigned char f36_filament_tpu[] = {
#embed "../../presets/prusa-mk4s/filament_TPU.json"
};
static const unsigned char f36_machine[] = {
#embed "../../presets/prusa-mk4s/machine.json"
};
static const unsigned char f36_process_fine[] = {
#embed "../../presets/prusa-mk4s/process_fine.json"
};
static const unsigned char f36_process_optimal[] = {
#embed "../../presets/prusa-mk4s/process_optimal.json"
};
static const unsigned char f36_process_standard[] = {
#embed "../../presets/prusa-mk4s/process_standard.json"
};
static const unsigned char f36_process_strength[] = {
#embed "../../presets/prusa-mk4s/process_strength.json"
};
static const PresetFile files36[] = {
    {"filament_ABS.json", f36_filament_abs, sizeof f36_filament_abs},
    {"filament_ASA.json", f36_filament_asa, sizeof f36_filament_asa},
    {"filament_PETG.json", f36_filament_petg, sizeof f36_filament_petg},
    {"filament_PLA.json", f36_filament_pla, sizeof f36_filament_pla},
    {"filament_TPU.json", f36_filament_tpu, sizeof f36_filament_tpu},
    {"machine.json", f36_machine, sizeof f36_machine},
    {"process_fine.json", f36_process_fine, sizeof f36_process_fine},
    {"process_optimal.json", f36_process_optimal, sizeof f36_process_optimal},
    {"process_standard.json", f36_process_standard, sizeof f36_process_standard},
    {"process_strength.json", f36_process_strength, sizeof f36_process_strength},
};
static const unsigned char f37_filament_abs[] = {
#embed "../../presets/prusa-xl/filament_ABS.json"
};
static const unsigned char f37_filament_asa[] = {
#embed "../../presets/prusa-xl/filament_ASA.json"
};
static const unsigned char f37_filament_petg[] = {
#embed "../../presets/prusa-xl/filament_PETG.json"
};
static const unsigned char f37_filament_pla[] = {
#embed "../../presets/prusa-xl/filament_PLA.json"
};
static const unsigned char f37_filament_tpu[] = {
#embed "../../presets/prusa-xl/filament_TPU.json"
};
static const unsigned char f37_machine[] = {
#embed "../../presets/prusa-xl/machine.json"
};
static const unsigned char f37_process_draft[] = {
#embed "../../presets/prusa-xl/process_draft.json"
};
static const unsigned char f37_process_fine[] = {
#embed "../../presets/prusa-xl/process_fine.json"
};
static const unsigned char f37_process_optimal[] = {
#embed "../../presets/prusa-xl/process_optimal.json"
};
static const unsigned char f37_process_standard[] = {
#embed "../../presets/prusa-xl/process_standard.json"
};
static const unsigned char f37_process_strength[] = {
#embed "../../presets/prusa-xl/process_strength.json"
};
static const PresetFile files37[] = {
    {"filament_ABS.json", f37_filament_abs, sizeof f37_filament_abs},
    {"filament_ASA.json", f37_filament_asa, sizeof f37_filament_asa},
    {"filament_PETG.json", f37_filament_petg, sizeof f37_filament_petg},
    {"filament_PLA.json", f37_filament_pla, sizeof f37_filament_pla},
    {"filament_TPU.json", f37_filament_tpu, sizeof f37_filament_tpu},
    {"machine.json", f37_machine, sizeof f37_machine},
    {"process_draft.json", f37_process_draft, sizeof f37_process_draft},
    {"process_fine.json", f37_process_fine, sizeof f37_process_fine},
    {"process_optimal.json", f37_process_optimal, sizeof f37_process_optimal},
    {"process_standard.json", f37_process_standard, sizeof f37_process_standard},
    {"process_strength.json", f37_process_strength, sizeof f37_process_strength},
};
static const unsigned char f38_filament_abs[] = {
#embed "../../presets/qidi-plus4/filament_ABS.json"
};
static const unsigned char f38_filament_asa[] = {
#embed "../../presets/qidi-plus4/filament_ASA.json"
};
static const unsigned char f38_filament_pa_cf[] = {
#embed "../../presets/qidi-plus4/filament_PA-CF.json"
};
static const unsigned char f38_filament_petg_cf[] = {
#embed "../../presets/qidi-plus4/filament_PETG-CF.json"
};
static const unsigned char f38_filament_petg[] = {
#embed "../../presets/qidi-plus4/filament_PETG.json"
};
static const unsigned char f38_filament_pla_cf[] = {
#embed "../../presets/qidi-plus4/filament_PLA-CF.json"
};
static const unsigned char f38_filament_pla[] = {
#embed "../../presets/qidi-plus4/filament_PLA.json"
};
static const unsigned char f38_filament_tpu[] = {
#embed "../../presets/qidi-plus4/filament_TPU.json"
};
static const unsigned char f38_machine[] = {
#embed "../../presets/qidi-plus4/machine.json"
};
static const unsigned char f38_process_draft[] = {
#embed "../../presets/qidi-plus4/process_draft.json"
};
static const unsigned char f38_process_extra_draft[] = {
#embed "../../presets/qidi-plus4/process_extra_draft.json"
};
static const unsigned char f38_process_fine[] = {
#embed "../../presets/qidi-plus4/process_fine.json"
};
static const unsigned char f38_process_optimal[] = {
#embed "../../presets/qidi-plus4/process_optimal.json"
};
static const unsigned char f38_process_standard[] = {
#embed "../../presets/qidi-plus4/process_standard.json"
};
static const PresetFile files38[] = {
    {"filament_ABS.json", f38_filament_abs, sizeof f38_filament_abs},
    {"filament_ASA.json", f38_filament_asa, sizeof f38_filament_asa},
    {"filament_PA-CF.json", f38_filament_pa_cf, sizeof f38_filament_pa_cf},
    {"filament_PETG-CF.json", f38_filament_petg_cf, sizeof f38_filament_petg_cf},
    {"filament_PETG.json", f38_filament_petg, sizeof f38_filament_petg},
    {"filament_PLA-CF.json", f38_filament_pla_cf, sizeof f38_filament_pla_cf},
    {"filament_PLA.json", f38_filament_pla, sizeof f38_filament_pla},
    {"filament_TPU.json", f38_filament_tpu, sizeof f38_filament_tpu},
    {"machine.json", f38_machine, sizeof f38_machine},
    {"process_draft.json", f38_process_draft, sizeof f38_process_draft},
    {"process_extra_draft.json", f38_process_extra_draft, sizeof f38_process_extra_draft},
    {"process_fine.json", f38_process_fine, sizeof f38_process_fine},
    {"process_optimal.json", f38_process_optimal, sizeof f38_process_optimal},
    {"process_standard.json", f38_process_standard, sizeof f38_process_standard},
};
static const unsigned char f39_filament_abs[] = {
#embed "../../presets/qidi-q1-pro/filament_ABS.json"
};
static const unsigned char f39_filament_asa[] = {
#embed "../../presets/qidi-q1-pro/filament_ASA.json"
};
static const unsigned char f39_filament_pa_cf[] = {
#embed "../../presets/qidi-q1-pro/filament_PA-CF.json"
};
static const unsigned char f39_filament_petg_cf[] = {
#embed "../../presets/qidi-q1-pro/filament_PETG-CF.json"
};
static const unsigned char f39_filament_petg[] = {
#embed "../../presets/qidi-q1-pro/filament_PETG.json"
};
static const unsigned char f39_filament_pla_cf[] = {
#embed "../../presets/qidi-q1-pro/filament_PLA-CF.json"
};
static const unsigned char f39_filament_pla[] = {
#embed "../../presets/qidi-q1-pro/filament_PLA.json"
};
static const unsigned char f39_filament_tpu[] = {
#embed "../../presets/qidi-q1-pro/filament_TPU.json"
};
static const unsigned char f39_machine[] = {
#embed "../../presets/qidi-q1-pro/machine.json"
};
static const unsigned char f39_process_draft[] = {
#embed "../../presets/qidi-q1-pro/process_draft.json"
};
static const unsigned char f39_process_extra_draft[] = {
#embed "../../presets/qidi-q1-pro/process_extra_draft.json"
};
static const unsigned char f39_process_fine[] = {
#embed "../../presets/qidi-q1-pro/process_fine.json"
};
static const unsigned char f39_process_optimal[] = {
#embed "../../presets/qidi-q1-pro/process_optimal.json"
};
static const unsigned char f39_process_standard[] = {
#embed "../../presets/qidi-q1-pro/process_standard.json"
};
static const PresetFile files39[] = {
    {"filament_ABS.json", f39_filament_abs, sizeof f39_filament_abs},
    {"filament_ASA.json", f39_filament_asa, sizeof f39_filament_asa},
    {"filament_PA-CF.json", f39_filament_pa_cf, sizeof f39_filament_pa_cf},
    {"filament_PETG-CF.json", f39_filament_petg_cf, sizeof f39_filament_petg_cf},
    {"filament_PETG.json", f39_filament_petg, sizeof f39_filament_petg},
    {"filament_PLA-CF.json", f39_filament_pla_cf, sizeof f39_filament_pla_cf},
    {"filament_PLA.json", f39_filament_pla, sizeof f39_filament_pla},
    {"filament_TPU.json", f39_filament_tpu, sizeof f39_filament_tpu},
    {"machine.json", f39_machine, sizeof f39_machine},
    {"process_draft.json", f39_process_draft, sizeof f39_process_draft},
    {"process_extra_draft.json", f39_process_extra_draft, sizeof f39_process_extra_draft},
    {"process_fine.json", f39_process_fine, sizeof f39_process_fine},
    {"process_optimal.json", f39_process_optimal, sizeof f39_process_optimal},
    {"process_standard.json", f39_process_standard, sizeof f39_process_standard},
};
static const unsigned char f40_filament_abs[] = {
#embed "../../presets/qidi-q2/filament_ABS.json"
};
static const unsigned char f40_filament_asa[] = {
#embed "../../presets/qidi-q2/filament_ASA.json"
};
static const unsigned char f40_filament_pa_cf[] = {
#embed "../../presets/qidi-q2/filament_PA-CF.json"
};
static const unsigned char f40_filament_petg_cf[] = {
#embed "../../presets/qidi-q2/filament_PETG-CF.json"
};
static const unsigned char f40_filament_petg[] = {
#embed "../../presets/qidi-q2/filament_PETG.json"
};
static const unsigned char f40_filament_pla_cf[] = {
#embed "../../presets/qidi-q2/filament_PLA-CF.json"
};
static const unsigned char f40_filament_pla[] = {
#embed "../../presets/qidi-q2/filament_PLA.json"
};
static const unsigned char f40_filament_tpu[] = {
#embed "../../presets/qidi-q2/filament_TPU.json"
};
static const unsigned char f40_machine[] = {
#embed "../../presets/qidi-q2/machine.json"
};
static const unsigned char f40_process_draft[] = {
#embed "../../presets/qidi-q2/process_draft.json"
};
static const unsigned char f40_process_extra_draft[] = {
#embed "../../presets/qidi-q2/process_extra_draft.json"
};
static const unsigned char f40_process_fine[] = {
#embed "../../presets/qidi-q2/process_fine.json"
};
static const unsigned char f40_process_optimal[] = {
#embed "../../presets/qidi-q2/process_optimal.json"
};
static const unsigned char f40_process_standard[] = {
#embed "../../presets/qidi-q2/process_standard.json"
};
static const PresetFile files40[] = {
    {"filament_ABS.json", f40_filament_abs, sizeof f40_filament_abs},
    {"filament_ASA.json", f40_filament_asa, sizeof f40_filament_asa},
    {"filament_PA-CF.json", f40_filament_pa_cf, sizeof f40_filament_pa_cf},
    {"filament_PETG-CF.json", f40_filament_petg_cf, sizeof f40_filament_petg_cf},
    {"filament_PETG.json", f40_filament_petg, sizeof f40_filament_petg},
    {"filament_PLA-CF.json", f40_filament_pla_cf, sizeof f40_filament_pla_cf},
    {"filament_PLA.json", f40_filament_pla, sizeof f40_filament_pla},
    {"filament_TPU.json", f40_filament_tpu, sizeof f40_filament_tpu},
    {"machine.json", f40_machine, sizeof f40_machine},
    {"process_draft.json", f40_process_draft, sizeof f40_process_draft},
    {"process_extra_draft.json", f40_process_extra_draft, sizeof f40_process_extra_draft},
    {"process_fine.json", f40_process_fine, sizeof f40_process_fine},
    {"process_optimal.json", f40_process_optimal, sizeof f40_process_optimal},
    {"process_standard.json", f40_process_standard, sizeof f40_process_standard},
};
static const unsigned char f41_filament_abs[] = {
#embed "../../presets/qidi-xmax3/filament_ABS.json"
};
static const unsigned char f41_filament_asa[] = {
#embed "../../presets/qidi-xmax3/filament_ASA.json"
};
static const unsigned char f41_filament_pa_cf[] = {
#embed "../../presets/qidi-xmax3/filament_PA-CF.json"
};
static const unsigned char f41_filament_petg_cf[] = {
#embed "../../presets/qidi-xmax3/filament_PETG-CF.json"
};
static const unsigned char f41_filament_petg[] = {
#embed "../../presets/qidi-xmax3/filament_PETG.json"
};
static const unsigned char f41_filament_pla_cf[] = {
#embed "../../presets/qidi-xmax3/filament_PLA-CF.json"
};
static const unsigned char f41_filament_pla[] = {
#embed "../../presets/qidi-xmax3/filament_PLA.json"
};
static const unsigned char f41_filament_tpu[] = {
#embed "../../presets/qidi-xmax3/filament_TPU.json"
};
static const unsigned char f41_machine[] = {
#embed "../../presets/qidi-xmax3/machine.json"
};
static const unsigned char f41_process_draft[] = {
#embed "../../presets/qidi-xmax3/process_draft.json"
};
static const unsigned char f41_process_extra_draft[] = {
#embed "../../presets/qidi-xmax3/process_extra_draft.json"
};
static const unsigned char f41_process_fine[] = {
#embed "../../presets/qidi-xmax3/process_fine.json"
};
static const unsigned char f41_process_optimal[] = {
#embed "../../presets/qidi-xmax3/process_optimal.json"
};
static const unsigned char f41_process_standard[] = {
#embed "../../presets/qidi-xmax3/process_standard.json"
};
static const PresetFile files41[] = {
    {"filament_ABS.json", f41_filament_abs, sizeof f41_filament_abs},
    {"filament_ASA.json", f41_filament_asa, sizeof f41_filament_asa},
    {"filament_PA-CF.json", f41_filament_pa_cf, sizeof f41_filament_pa_cf},
    {"filament_PETG-CF.json", f41_filament_petg_cf, sizeof f41_filament_petg_cf},
    {"filament_PETG.json", f41_filament_petg, sizeof f41_filament_petg},
    {"filament_PLA-CF.json", f41_filament_pla_cf, sizeof f41_filament_pla_cf},
    {"filament_PLA.json", f41_filament_pla, sizeof f41_filament_pla},
    {"filament_TPU.json", f41_filament_tpu, sizeof f41_filament_tpu},
    {"machine.json", f41_machine, sizeof f41_machine},
    {"process_draft.json", f41_process_draft, sizeof f41_process_draft},
    {"process_extra_draft.json", f41_process_extra_draft, sizeof f41_process_extra_draft},
    {"process_fine.json", f41_process_fine, sizeof f41_process_fine},
    {"process_optimal.json", f41_process_optimal, sizeof f41_process_optimal},
    {"process_standard.json", f41_process_standard, sizeof f41_process_standard},
};
static const unsigned char f42_filament_abs[] = {
#embed "../../presets/ratrig-vcore4-300/filament_ABS.json"
};
static const unsigned char f42_filament_asa[] = {
#embed "../../presets/ratrig-vcore4-300/filament_ASA.json"
};
static const unsigned char f42_filament_pa_cf[] = {
#embed "../../presets/ratrig-vcore4-300/filament_PA-CF.json"
};
static const unsigned char f42_filament_petg[] = {
#embed "../../presets/ratrig-vcore4-300/filament_PETG.json"
};
static const unsigned char f42_filament_pla_cf[] = {
#embed "../../presets/ratrig-vcore4-300/filament_PLA-CF.json"
};
static const unsigned char f42_filament_pla[] = {
#embed "../../presets/ratrig-vcore4-300/filament_PLA.json"
};
static const unsigned char f42_filament_tpu[] = {
#embed "../../presets/ratrig-vcore4-300/filament_TPU.json"
};
static const unsigned char f42_machine[] = {
#embed "../../presets/ratrig-vcore4-300/machine.json"
};
static const unsigned char f42_process_draft[] = {
#embed "../../presets/ratrig-vcore4-300/process_draft.json"
};
static const unsigned char f42_process_standard[] = {
#embed "../../presets/ratrig-vcore4-300/process_standard.json"
};
static const PresetFile files42[] = {
    {"filament_ABS.json", f42_filament_abs, sizeof f42_filament_abs},
    {"filament_ASA.json", f42_filament_asa, sizeof f42_filament_asa},
    {"filament_PA-CF.json", f42_filament_pa_cf, sizeof f42_filament_pa_cf},
    {"filament_PETG.json", f42_filament_petg, sizeof f42_filament_petg},
    {"filament_PLA-CF.json", f42_filament_pla_cf, sizeof f42_filament_pla_cf},
    {"filament_PLA.json", f42_filament_pla, sizeof f42_filament_pla},
    {"filament_TPU.json", f42_filament_tpu, sizeof f42_filament_tpu},
    {"machine.json", f42_machine, sizeof f42_machine},
    {"process_draft.json", f42_process_draft, sizeof f42_process_draft},
    {"process_standard.json", f42_process_standard, sizeof f42_process_standard},
};
static const unsigned char f43_filament_abs[] = {
#embed "../../presets/sovol-sv06-ace/filament_ABS.json"
};
static const unsigned char f43_filament_petg[] = {
#embed "../../presets/sovol-sv06-ace/filament_PETG.json"
};
static const unsigned char f43_filament_pla[] = {
#embed "../../presets/sovol-sv06-ace/filament_PLA.json"
};
static const unsigned char f43_filament_tpu[] = {
#embed "../../presets/sovol-sv06-ace/filament_TPU.json"
};
static const unsigned char f43_machine[] = {
#embed "../../presets/sovol-sv06-ace/machine.json"
};
static const unsigned char f43_process_extra_draft[] = {
#embed "../../presets/sovol-sv06-ace/process_extra_draft.json"
};
static const unsigned char f43_process_fine[] = {
#embed "../../presets/sovol-sv06-ace/process_fine.json"
};
static const unsigned char f43_process_standard[] = {
#embed "../../presets/sovol-sv06-ace/process_standard.json"
};
static const PresetFile files43[] = {
    {"filament_ABS.json", f43_filament_abs, sizeof f43_filament_abs},
    {"filament_PETG.json", f43_filament_petg, sizeof f43_filament_petg},
    {"filament_PLA.json", f43_filament_pla, sizeof f43_filament_pla},
    {"filament_TPU.json", f43_filament_tpu, sizeof f43_filament_tpu},
    {"machine.json", f43_machine, sizeof f43_machine},
    {"process_extra_draft.json", f43_process_extra_draft, sizeof f43_process_extra_draft},
    {"process_fine.json", f43_process_fine, sizeof f43_process_fine},
    {"process_standard.json", f43_process_standard, sizeof f43_process_standard},
};
static const unsigned char f44_filament_abs[] = {
#embed "../../presets/sovol-sv08/filament_ABS.json"
};
static const unsigned char f44_filament_petg[] = {
#embed "../../presets/sovol-sv08/filament_PETG.json"
};
static const unsigned char f44_filament_pla[] = {
#embed "../../presets/sovol-sv08/filament_PLA.json"
};
static const unsigned char f44_filament_tpu[] = {
#embed "../../presets/sovol-sv08/filament_TPU.json"
};
static const unsigned char f44_machine[] = {
#embed "../../presets/sovol-sv08/machine.json"
};
static const unsigned char f44_process_optimal[] = {
#embed "../../presets/sovol-sv08/process_optimal.json"
};
static const unsigned char f44_process_standard[] = {
#embed "../../presets/sovol-sv08/process_standard.json"
};
static const PresetFile files44[] = {
    {"filament_ABS.json", f44_filament_abs, sizeof f44_filament_abs},
    {"filament_PETG.json", f44_filament_petg, sizeof f44_filament_petg},
    {"filament_PLA.json", f44_filament_pla, sizeof f44_filament_pla},
    {"filament_TPU.json", f44_filament_tpu, sizeof f44_filament_tpu},
    {"machine.json", f44_machine, sizeof f44_machine},
    {"process_optimal.json", f44_process_optimal, sizeof f44_process_optimal},
    {"process_standard.json", f44_process_standard, sizeof f44_process_standard},
};
static const unsigned char f45_filament_abs[] = {
#embed "../../presets/sovol-zero/filament_ABS.json"
};
static const unsigned char f45_filament_petg[] = {
#embed "../../presets/sovol-zero/filament_PETG.json"
};
static const unsigned char f45_filament_pla[] = {
#embed "../../presets/sovol-zero/filament_PLA.json"
};
static const unsigned char f45_filament_tpu[] = {
#embed "../../presets/sovol-zero/filament_TPU.json"
};
static const unsigned char f45_machine[] = {
#embed "../../presets/sovol-zero/machine.json"
};
static const unsigned char f45_process_extra_draft[] = {
#embed "../../presets/sovol-zero/process_extra_draft.json"
};
static const unsigned char f45_process_fine[] = {
#embed "../../presets/sovol-zero/process_fine.json"
};
static const unsigned char f45_process_standard[] = {
#embed "../../presets/sovol-zero/process_standard.json"
};
static const PresetFile files45[] = {
    {"filament_ABS.json", f45_filament_abs, sizeof f45_filament_abs},
    {"filament_PETG.json", f45_filament_petg, sizeof f45_filament_petg},
    {"filament_PLA.json", f45_filament_pla, sizeof f45_filament_pla},
    {"filament_TPU.json", f45_filament_tpu, sizeof f45_filament_tpu},
    {"machine.json", f45_machine, sizeof f45_machine},
    {"process_extra_draft.json", f45_process_extra_draft, sizeof f45_process_extra_draft},
    {"process_fine.json", f45_process_fine, sizeof f45_process_fine},
    {"process_standard.json", f45_process_standard, sizeof f45_process_standard},
};
static const unsigned char f46_filament_abs[] = {
#embed "../../presets/voron-0.1/filament_ABS.json"
};
static const unsigned char f46_filament_asa[] = {
#embed "../../presets/voron-0.1/filament_ASA.json"
};
static const unsigned char f46_filament_pa_cf[] = {
#embed "../../presets/voron-0.1/filament_PA-CF.json"
};
static const unsigned char f46_filament_petg_cf[] = {
#embed "../../presets/voron-0.1/filament_PETG-CF.json"
};
static const unsigned char f46_filament_petg[] = {
#embed "../../presets/voron-0.1/filament_PETG.json"
};
static const unsigned char f46_filament_pla_cf[] = {
#embed "../../presets/voron-0.1/filament_PLA-CF.json"
};
static const unsigned char f46_filament_pla[] = {
#embed "../../presets/voron-0.1/filament_PLA.json"
};
static const unsigned char f46_filament_tpu[] = {
#embed "../../presets/voron-0.1/filament_TPU.json"
};
static const unsigned char f46_machine[] = {
#embed "../../presets/voron-0.1/machine.json"
};
static const unsigned char f46_process_draft[] = {
#embed "../../presets/voron-0.1/process_draft.json"
};
static const unsigned char f46_process_extra_draft[] = {
#embed "../../presets/voron-0.1/process_extra_draft.json"
};
static const unsigned char f46_process_fine[] = {
#embed "../../presets/voron-0.1/process_fine.json"
};
static const unsigned char f46_process_optimal[] = {
#embed "../../presets/voron-0.1/process_optimal.json"
};
static const unsigned char f46_process_standard[] = {
#embed "../../presets/voron-0.1/process_standard.json"
};
static const PresetFile files46[] = {
    {"filament_ABS.json", f46_filament_abs, sizeof f46_filament_abs},
    {"filament_ASA.json", f46_filament_asa, sizeof f46_filament_asa},
    {"filament_PA-CF.json", f46_filament_pa_cf, sizeof f46_filament_pa_cf},
    {"filament_PETG-CF.json", f46_filament_petg_cf, sizeof f46_filament_petg_cf},
    {"filament_PETG.json", f46_filament_petg, sizeof f46_filament_petg},
    {"filament_PLA-CF.json", f46_filament_pla_cf, sizeof f46_filament_pla_cf},
    {"filament_PLA.json", f46_filament_pla, sizeof f46_filament_pla},
    {"filament_TPU.json", f46_filament_tpu, sizeof f46_filament_tpu},
    {"machine.json", f46_machine, sizeof f46_machine},
    {"process_draft.json", f46_process_draft, sizeof f46_process_draft},
    {"process_extra_draft.json", f46_process_extra_draft, sizeof f46_process_extra_draft},
    {"process_fine.json", f46_process_fine, sizeof f46_process_fine},
    {"process_optimal.json", f46_process_optimal, sizeof f46_process_optimal},
    {"process_standard.json", f46_process_standard, sizeof f46_process_standard},
};
static const unsigned char f47_filament_abs[] = {
#embed "../../presets/voron-2.4-300/filament_ABS.json"
};
static const unsigned char f47_filament_asa[] = {
#embed "../../presets/voron-2.4-300/filament_ASA.json"
};
static const unsigned char f47_filament_pa_cf[] = {
#embed "../../presets/voron-2.4-300/filament_PA-CF.json"
};
static const unsigned char f47_filament_petg_cf[] = {
#embed "../../presets/voron-2.4-300/filament_PETG-CF.json"
};
static const unsigned char f47_filament_petg[] = {
#embed "../../presets/voron-2.4-300/filament_PETG.json"
};
static const unsigned char f47_filament_pla_cf[] = {
#embed "../../presets/voron-2.4-300/filament_PLA-CF.json"
};
static const unsigned char f47_filament_pla[] = {
#embed "../../presets/voron-2.4-300/filament_PLA.json"
};
static const unsigned char f47_filament_tpu[] = {
#embed "../../presets/voron-2.4-300/filament_TPU.json"
};
static const unsigned char f47_machine[] = {
#embed "../../presets/voron-2.4-300/machine.json"
};
static const unsigned char f47_process_draft[] = {
#embed "../../presets/voron-2.4-300/process_draft.json"
};
static const unsigned char f47_process_extra_draft[] = {
#embed "../../presets/voron-2.4-300/process_extra_draft.json"
};
static const unsigned char f47_process_fine[] = {
#embed "../../presets/voron-2.4-300/process_fine.json"
};
static const unsigned char f47_process_optimal[] = {
#embed "../../presets/voron-2.4-300/process_optimal.json"
};
static const unsigned char f47_process_standard[] = {
#embed "../../presets/voron-2.4-300/process_standard.json"
};
static const PresetFile files47[] = {
    {"filament_ABS.json", f47_filament_abs, sizeof f47_filament_abs},
    {"filament_ASA.json", f47_filament_asa, sizeof f47_filament_asa},
    {"filament_PA-CF.json", f47_filament_pa_cf, sizeof f47_filament_pa_cf},
    {"filament_PETG-CF.json", f47_filament_petg_cf, sizeof f47_filament_petg_cf},
    {"filament_PETG.json", f47_filament_petg, sizeof f47_filament_petg},
    {"filament_PLA-CF.json", f47_filament_pla_cf, sizeof f47_filament_pla_cf},
    {"filament_PLA.json", f47_filament_pla, sizeof f47_filament_pla},
    {"filament_TPU.json", f47_filament_tpu, sizeof f47_filament_tpu},
    {"machine.json", f47_machine, sizeof f47_machine},
    {"process_draft.json", f47_process_draft, sizeof f47_process_draft},
    {"process_extra_draft.json", f47_process_extra_draft, sizeof f47_process_extra_draft},
    {"process_fine.json", f47_process_fine, sizeof f47_process_fine},
    {"process_optimal.json", f47_process_optimal, sizeof f47_process_optimal},
    {"process_standard.json", f47_process_standard, sizeof f47_process_standard},
};
static const unsigned char f48_filament_abs[] = {
#embed "../../presets/voron-2.4-350/filament_ABS.json"
};
static const unsigned char f48_filament_asa[] = {
#embed "../../presets/voron-2.4-350/filament_ASA.json"
};
static const unsigned char f48_filament_pa_cf[] = {
#embed "../../presets/voron-2.4-350/filament_PA-CF.json"
};
static const unsigned char f48_filament_petg_cf[] = {
#embed "../../presets/voron-2.4-350/filament_PETG-CF.json"
};
static const unsigned char f48_filament_petg[] = {
#embed "../../presets/voron-2.4-350/filament_PETG.json"
};
static const unsigned char f48_filament_pla_cf[] = {
#embed "../../presets/voron-2.4-350/filament_PLA-CF.json"
};
static const unsigned char f48_filament_pla[] = {
#embed "../../presets/voron-2.4-350/filament_PLA.json"
};
static const unsigned char f48_filament_tpu[] = {
#embed "../../presets/voron-2.4-350/filament_TPU.json"
};
static const unsigned char f48_machine[] = {
#embed "../../presets/voron-2.4-350/machine.json"
};
static const unsigned char f48_process_draft[] = {
#embed "../../presets/voron-2.4-350/process_draft.json"
};
static const unsigned char f48_process_extra_draft[] = {
#embed "../../presets/voron-2.4-350/process_extra_draft.json"
};
static const unsigned char f48_process_fine[] = {
#embed "../../presets/voron-2.4-350/process_fine.json"
};
static const unsigned char f48_process_optimal[] = {
#embed "../../presets/voron-2.4-350/process_optimal.json"
};
static const unsigned char f48_process_standard[] = {
#embed "../../presets/voron-2.4-350/process_standard.json"
};
static const PresetFile files48[] = {
    {"filament_ABS.json", f48_filament_abs, sizeof f48_filament_abs},
    {"filament_ASA.json", f48_filament_asa, sizeof f48_filament_asa},
    {"filament_PA-CF.json", f48_filament_pa_cf, sizeof f48_filament_pa_cf},
    {"filament_PETG-CF.json", f48_filament_petg_cf, sizeof f48_filament_petg_cf},
    {"filament_PETG.json", f48_filament_petg, sizeof f48_filament_petg},
    {"filament_PLA-CF.json", f48_filament_pla_cf, sizeof f48_filament_pla_cf},
    {"filament_PLA.json", f48_filament_pla, sizeof f48_filament_pla},
    {"filament_TPU.json", f48_filament_tpu, sizeof f48_filament_tpu},
    {"machine.json", f48_machine, sizeof f48_machine},
    {"process_draft.json", f48_process_draft, sizeof f48_process_draft},
    {"process_extra_draft.json", f48_process_extra_draft, sizeof f48_process_extra_draft},
    {"process_fine.json", f48_process_fine, sizeof f48_process_fine},
    {"process_optimal.json", f48_process_optimal, sizeof f48_process_optimal},
    {"process_standard.json", f48_process_standard, sizeof f48_process_standard},
};
static const unsigned char f49_filament_abs[] = {
#embed "../../presets/voron-trident-300/filament_ABS.json"
};
static const unsigned char f49_filament_asa[] = {
#embed "../../presets/voron-trident-300/filament_ASA.json"
};
static const unsigned char f49_filament_pa_cf[] = {
#embed "../../presets/voron-trident-300/filament_PA-CF.json"
};
static const unsigned char f49_filament_petg_cf[] = {
#embed "../../presets/voron-trident-300/filament_PETG-CF.json"
};
static const unsigned char f49_filament_petg[] = {
#embed "../../presets/voron-trident-300/filament_PETG.json"
};
static const unsigned char f49_filament_pla_cf[] = {
#embed "../../presets/voron-trident-300/filament_PLA-CF.json"
};
static const unsigned char f49_filament_pla[] = {
#embed "../../presets/voron-trident-300/filament_PLA.json"
};
static const unsigned char f49_filament_tpu[] = {
#embed "../../presets/voron-trident-300/filament_TPU.json"
};
static const unsigned char f49_machine[] = {
#embed "../../presets/voron-trident-300/machine.json"
};
static const unsigned char f49_process_draft[] = {
#embed "../../presets/voron-trident-300/process_draft.json"
};
static const unsigned char f49_process_extra_draft[] = {
#embed "../../presets/voron-trident-300/process_extra_draft.json"
};
static const unsigned char f49_process_fine[] = {
#embed "../../presets/voron-trident-300/process_fine.json"
};
static const unsigned char f49_process_optimal[] = {
#embed "../../presets/voron-trident-300/process_optimal.json"
};
static const unsigned char f49_process_standard[] = {
#embed "../../presets/voron-trident-300/process_standard.json"
};
static const PresetFile files49[] = {
    {"filament_ABS.json", f49_filament_abs, sizeof f49_filament_abs},
    {"filament_ASA.json", f49_filament_asa, sizeof f49_filament_asa},
    {"filament_PA-CF.json", f49_filament_pa_cf, sizeof f49_filament_pa_cf},
    {"filament_PETG-CF.json", f49_filament_petg_cf, sizeof f49_filament_petg_cf},
    {"filament_PETG.json", f49_filament_petg, sizeof f49_filament_petg},
    {"filament_PLA-CF.json", f49_filament_pla_cf, sizeof f49_filament_pla_cf},
    {"filament_PLA.json", f49_filament_pla, sizeof f49_filament_pla},
    {"filament_TPU.json", f49_filament_tpu, sizeof f49_filament_tpu},
    {"machine.json", f49_machine, sizeof f49_machine},
    {"process_draft.json", f49_process_draft, sizeof f49_process_draft},
    {"process_extra_draft.json", f49_process_extra_draft, sizeof f49_process_extra_draft},
    {"process_fine.json", f49_process_fine, sizeof f49_process_fine},
    {"process_optimal.json", f49_process_optimal, sizeof f49_process_optimal},
    {"process_standard.json", f49_process_standard, sizeof f49_process_standard},
};

static const FamilyFiles FAMILY_FILES[] = {
    {"anycubic-kobra-2-pro", files0, COUNT_OF(files0)},
    {"anycubic-kobra-3-max", files1, COUNT_OF(files1)},
    {"anycubic-kobra-s1", files2, COUNT_OF(files2)},
    {"bambu-a1", files3, COUNT_OF(files3)},
    {"bambu-a1-mini", files4, COUNT_OF(files4)},
    {"bambu-h2d", files5, COUNT_OF(files5)},
    {"bambu-h2s", files6, COUNT_OF(files6)},
    {"bambu-p1p", files7, COUNT_OF(files7)},
    {"bambu-p1s", files8, COUNT_OF(files8)},
    {"bambu-p2s", files9, COUNT_OF(files9)},
    {"bambu-x1c", files10, COUNT_OF(files10)},
    {"bambu-x1e", files11, COUNT_OF(files11)},
    {"creality-ender3-v2", files12, COUNT_OF(files12)},
    {"creality-ender3-v3", files13, COUNT_OF(files13)},
    {"creality-ender3-v3-ke", files14, COUNT_OF(files14)},
    {"creality-ender3-v3-se", files15, COUNT_OF(files15)},
    {"creality-hi", files16, COUNT_OF(files16)},
    {"creality-k1", files17, COUNT_OF(files17)},
    {"creality-k1-max", files18, COUNT_OF(files18)},
    {"creality-k1c", files19, COUNT_OF(files19)},
    {"creality-k2-plus", files20, COUNT_OF(files20)},
    {"creality-k2-pro", files21, COUNT_OF(files21)},
    {"elegoo-cc", files22, COUNT_OF(files22)},
    {"elegoo-cc2", files23, COUNT_OF(files23)},
    {"elegoo-neptune3-pro", files24, COUNT_OF(files24)},
    {"elegoo-neptune4-max", files25, COUNT_OF(files25)},
    {"elegoo-neptune4-pro", files26, COUNT_OF(files26)},
    {"flashforge-ad5m", files27, COUNT_OF(files27)},
    {"flashforge-ad5m-pro", files28, COUNT_OF(files28)},
    {"flashforge-ad5x", files29, COUNT_OF(files29)},
    {"prusa-core-one", files30, COUNT_OF(files30)},
    {"prusa-core-one-l", files31, COUNT_OF(files31)},
    {"prusa-mini", files32, COUNT_OF(files32)},
    {"prusa-mk3.5", files33, COUNT_OF(files33)},
    {"prusa-mk3s", files34, COUNT_OF(files34)},
    {"prusa-mk4", files35, COUNT_OF(files35)},
    {"prusa-mk4s", files36, COUNT_OF(files36)},
    {"prusa-xl", files37, COUNT_OF(files37)},
    {"qidi-plus4", files38, COUNT_OF(files38)},
    {"qidi-q1-pro", files39, COUNT_OF(files39)},
    {"qidi-q2", files40, COUNT_OF(files40)},
    {"qidi-xmax3", files41, COUNT_OF(files41)},
    {"ratrig-vcore4-300", files42, COUNT_OF(files42)},
    {"sovol-sv06-ace", files43, COUNT_OF(files43)},
    {"sovol-sv08", files44, COUNT_OF(files44)},
    {"sovol-zero", files45, COUNT_OF(files45)},
    {"voron-0.1", files46, COUNT_OF(files46)},
    {"voron-2.4-300", files47, COUNT_OF(files47)},
    {"voron-2.4-350", files48, COUNT_OF(files48)},
    {"voron-trident-300", files49, COUNT_OF(files49)},
};

static const unsigned char manifest_json[] = {
#embed "../../presets/manifest.json"
};
