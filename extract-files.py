#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import importlib.util
import os
import tempfile
from pathlib import Path

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixups,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)
from extract_utils.tools import (
    DEFAULT_PATCHELF_VERSION,
    patchelf_version_path_map,
)
from extract_utils.utils import run_cmd


def _load_udals_fixup():
    path = (
        Path(__file__).resolve().parents[1]
        / 'sm8450-common/sensors/sensor-notifier/udals/extract_model.py'
    )
    spec = importlib.util.spec_from_file_location('extract_model', path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.fixup_model


fixup_model = _load_udals_fixup()

UDALS_SPEC = {
    'sha256': '186d5f610b9eb996242151b28f21c64d14b5452bd513fe57df019ae184a66577',
    'grid': 19,
    'block_size': 5,
    'gamma': {'addr': 0x112350},
    'msg_unknown1': 2,
    'sensor_owner': 'sns_tcs3701',
    'spatial': [0x116C40, 0x117788, 0x1182D0],
    'input_transform': 'affine',
    'input_offset': [10.0, 0.0, 0.0, 0.0],
    'input_divisor': [
        2037.0,
        {'addr': 0x112318},
        111953536.0,
        {'addr': 0x1123B8},
    ],
    'routing': 'per_channel',
    'normal_max_dbv': 2047,
    'dc_curve_max_dbv': 0,
    'networks': [
        {
            'base': 0x118E48,
            'layers': [128, 64, 32, 1],
            'output_bias': [{'addr': 0x112338}],
            'exponent': [{'addr': 0x1123F0}],
            'divisor': [{'addr': 0x1123D8}],
            'negative': 'allow',
        },
        {
            'base': 0x12E648,
            'layers': [128, 64, 32, 1],
            'output_bias': [{'addr': 0x1123C0}],
            'exponent': [{'addr': 0x112330}],
            'divisor': [{'addr': 0x112378}],
            'negative': 'allow',
        },
        {
            'base': 0x143E48,
            'layers': [128, 64, 32, 1],
            'output_bias': [{'addr': 0x112410}],
            'exponent': [4.25],
            'divisor': [{'addr': 0x1123C8}],
            'negative': 'allow',
        },
        {
            'base': 0x159648,
            'layers': [128, 64, 32, 1],
            'output_bias': [{'addr': 0x112408}],
            'exponent': [{'addr': 0x112320}],
            'divisor': [{'addr': 0x1123E8}],
            'negative': 'allow',
        },
    ],
    'lux': {
        'coef_scale': True,
        'divisor': 51200.0,
        'saturation_raw': 16775000.0,
        'saturation_lux': 200000.0,
    },
    'filter': {
        'median_window': 3,
        'deadband_strict_less': True,
        'deadband_tiers': [{'ratio': 0.05}],
    },
}

namespace_imports = [
    'device/xiaomi/sm8450-common',
    'hardware/qcom-caf/sm8450-6.6',
    'hardware/google/interfaces',
    'hardware/google/pixel/pixelstats',
    'hardware/google/pixel/power-libperfmgr',
    'hardware/lineage/interfaces/power-libperfmgr',
    'hardware/qcom-caf/common/libqti-perfd-client',
    'hardware/xiaomi',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/xiaomi/sm8450-common',
]

# C++ ABI imports of libSNPE.so and the camera libraries that ship their own
# libc++_shared.so, routed to it by libsnpe_cxxabi_shim
# (device/xiaomi/sm8450-common/compat/snpe_cxxabi.c)
snpe_cxxabi_symbols = [
    '__gxx_personality_v0',
    '__cxa_allocate_exception',
    '__cxa_free_exception',
    '__cxa_throw',
    '__cxa_rethrow',
    '__cxa_begin_catch',
    '__cxa_end_catch',
    '__cxa_bad_cast',
    '__cxa_call_unexpected',
    '__cxa_demangle',
    '__cxa_get_exception_ptr',
    '_ZSt17current_exceptionv',
    '_ZSt17rethrow_exceptionSt13exception_ptr',
    '_ZSt18uncaught_exceptionv',
    '_ZNSt13exception_ptrC1ERKS_',
    '_ZNSt13exception_ptrD1Ev',
    '_ZNSt13exception_ptraSERKS_',
    '_Znwm',
    '_Znam',
]


def rename_snpe_cxxabi_symbols(ctx, file, file_path, *args, **kwargs):
    with tempfile.NamedTemporaryFile('w', delete=False) as name_map:
        for symbol in snpe_cxxabi_symbols:
            name_map.write(f'{symbol} snpe_cxxabi_{symbol}\n')
    try:
        run_cmd(
            [
                patchelf_version_path_map[DEFAULT_PATCHELF_VERSION],
                '--rename-dynamic-symbols',
                name_map.name,
                file_path,
            ]
        )
    finally:
        os.unlink(name_map.name)


blob_fixups: blob_fixups_user_type = {
    'vendor/lib64/hw/camera.qcom.so': blob_fixup()
        .add_needed('libcamximageformatutils_shim.so'),
    (
        'vendor/etc/camera/marble_enhance_motiontuning.xml',
        'vendor/etc/camera/marble_motiontuning.xml',
    ): blob_fixup().regex_replace('xml=version', 'xml version'),
    'vendor/etc/camera/pureView_parameter.xml': blob_fixup().regex_replace(
        r'=([0-9]+)>', r'="\1">'
    ),
    'vendor/etc/sensors/udals-model.json': blob_fixup().call(
        fixup_model, UDALS_SPEC
    ),
    (
        'vendor/lib64/camera/plugins/com.xiaomi.plugin.mialgosnsc.so',
        'vendor/lib64/com.qti.feature2.anchorsync.so',
    ): blob_fixup().replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),
    (
        'vendor/lib64/hw/com.qti.chi.override.so',
        'vendor/lib64/libcamxcommonutils.so',
        'vendor/lib64/libmialgoengine.so',
    ): blob_fixup().add_needed('libprocessgroup_shim.so'),
    'vendor/lib64/libgf_hal.so': blob_fixup().binary_regex_replace(
        rb'\[%s\] openat: %s xiaomi_sysfs_fd,failed:\[fingerdown\]',
        b'[%s] openat: xiaomi_sysfs_fd,failed:[fingerdown]\x00\x00\x00',
    ),
    'vendor/etc/libnfc-nxp.conf': blob_fixup()
        .regex_replace('DEVICE_HOST_WHITE_LIST', 'DEVICE_HOST_ALLOW_LIST')
        .regex_replace(r'(NXPLOG_[A-Z]+_LOGLEVEL)=0x03', r'\1=0x01')
        .regex_replace('NFC_DEBUG_ENABLED=1', 'NFC_DEBUG_ENABLED=0'),
    (
        'vendor/lib64/libSNPE.so',
        'vendor/lib64/libcamera_scene.so',
        'vendor/lib64/libceres.so',
        'vendor/lib64/libmialgo_ai_vision.so',
        'vendor/lib64/libmialgo_ellc.so',
        'vendor/lib64/libmialgo_snsc.so',
        'vendor/lib64/librelight_only.so',
        'vendor/lib64/libsupermoon.so',
        'vendor/lib64/libvideofilter_only.so',
    ): blob_fixup()
        .call(rename_snpe_cxxabi_symbols, need_tmp_dir=False)
        .add_needed('libsnpe_cxxabi_shim.so'),
    # Silence batterysecret's 1.5 s klog_write spam (0x5018) and fix its double
    # close(w19) (0x50c8; keep branch-specific close at 0x50d8/0x5304).
    'vendor/bin/batterysecret': blob_fixup()
        .sig_replace(
            '60 00 80 52 ba 02 00 94 e8 d2 5f 39 28 06 00 36',
            '60 00 80 52 1f 20 03 d5 e8 d2 5f 39 28 06 00 36',
        )
        .sig_replace(
            'e0 03 13 2a f4 02 00 94 a8 02 14 2a a8 10 00 34',
            'e0 03 13 2a 1f 20 03 d5 a8 02 14 2a a8 10 00 34',
        ),
    'vendor/etc/init/hw/init.batterysecret.rc': blob_fixup()
        .regex_replace('group system system wakelock', 'group system system usb wakelock'),
    (
        'vendor/etc/displayconfig/display_id_4630946370515662721.xml',
        'vendor/etc/displayconfig/display_id_4630946370515662722.xml',
        'vendor/etc/displayconfig/display_id_4630946480857061761.xml',
        'vendor/etc/displayconfig/display_id_4630946480857061762.xml',
    ): blob_fixup()
        .regex_replace(
            r'(<screenBrightnessMap>\n        <point>\n            <value>)0\.000854597(</value>)',
            r'\g<1>0.00075\2',
        )
        .regex_replace(
            r'<minimumHdrPercentOfScreen>0</minimumHdrPercentOfScreen>',
            r'<minimumHdrPercentOfScreen>0.2</minimumHdrPercentOfScreen>',
        )
        .regex_replace(
            r'(</highBrightnessMode>\n)(    <ambientLightHorizonLong>)',
            r'\1'
            r'    <screenBrightnessRampFastDecrease>0.7047244</screenBrightnessRampFastDecrease>\n'
            r'    <screenBrightnessRampFastIncrease>0.7047244</screenBrightnessRampFastIncrease>\n'
            r'    <screenBrightnessRampSlowDecrease>0.05</screenBrightnessRampSlowDecrease>\n'
            r'    <screenBrightnessRampSlowIncrease>0.05</screenBrightnessRampSlowIncrease>\n'
            r'    <screenBrightnessRampIncreaseMaxMillis>2000</screenBrightnessRampIncreaseMaxMillis>\n'
            r'    <screenBrightnessRampDecreaseMaxMillis>3000</screenBrightnessRampDecreaseMaxMillis>\n'
            r'\2',
        )
        .regex_replace(
            r'(</highBrightnessMode>\n)(    <screenBrightnessRampFastDecrease>)',
            r'\1'
            r'    <refreshRate>\n'
            r'        <lowerBlockingZoneConfigs>\n'
            r'            <defaultRefreshRate>120</defaultRefreshRate>\n'
            r'            <blockingZoneThreshold>\n'
            r'                <displayBrightnessPoint>\n'
            r'                    <lux>-1</lux>\n'
            r'                    <nits>23.625</nits>\n'
            r'                </displayBrightnessPoint>\n'
            r'                <displayBrightnessPoint>\n'
            r'                    <lux>15</lux>\n'
            r'                    <nits>39.375</nits>\n'
            r'                </displayBrightnessPoint>\n'
            r'            </blockingZoneThreshold>\n'
            r'        </lowerBlockingZoneConfigs>\n'
            r'    </refreshRate>\n'
            r'\2',
        )
        .regex_replace(
            r'(<ambientLightHorizonShort>1000</ambientLightHorizonShort>\n)(</displayConfiguration>)',
            r'\1'
            r'    <evenDimmer enabled="true">\n'
            r'        <transitionPoint>0.002</transitionPoint>\n'
            r'        <brightnessMapping>\n'
            r'            <brightnessPoint>\n'
            r'                <nits>0.2</nits>\n'
            r'                <backlight>0.00075</backlight>\n'
            r'                <brightness>0.0</brightness>\n'
            r'            </brightnessPoint>\n'
            r'            <brightnessPoint>\n'
            r'                <nits>2.0</nits>\n'
            r'                <backlight>0.000854597</backlight>\n'
            r'                <brightness>0.002</brightness>\n'
            r'            </brightnessPoint>\n'
            r'            <brightnessPoint>\n'
            r'                <nits>500.0</nits>\n'
            r'                <backlight>0.499938</backlight>\n'
            r'                <brightness>0.499938</brightness>\n'
            r'            </brightnessPoint>\n'
            r'            <brightnessPoint>\n'
            r'                <nits>1000.0</nits>\n'
            r'                <backlight>1.0</backlight>\n'
            r'                <brightness>1.0</brightness>\n'
            r'            </brightnessPoint>\n'
            r'        </brightnessMapping>\n'
            r'        <luxToMinimumNitsMap>\n'
            r'            <point>\n'
            r'                <value>0</value>\n'
            r'                <nits>0.2</nits>\n'
            r'            </point>\n'
            r'            <point>\n'
            r'                <value>5</value>\n'
            r'                <nits>0.5</nits>\n'
            r'            </point>\n'
            r'            <point>\n'
            r'                <value>20</value>\n'
            r'                <nits>1.2</nits>\n'
            r'            </point>\n'
            r'            <point>\n'
            r'                <value>50</value>\n'
            r'                <nits>2.0</nits>\n'
            r'            </point>\n'
            r'        </luxToMinimumNitsMap>\n'
            r'    </evenDimmer>\n'
            r'\2',
        )
        .regex_replace(
            r'(<ambientLightHorizonShort>1000</ambientLightHorizonShort>\n)(    <evenDimmer enabled="true">)',
            r'\1'
            r'    <ambientBrightnessChangeThresholds>\n'
            r'        <brighteningThresholds>\n'
            r'            <minimum>2</minimum>\n'
            r'        </brighteningThresholds>\n'
            r'    </ambientBrightnessChangeThresholds>\n'
            r'    <ambientBrightnessChangeThresholdsIdle>\n'
            r'        <brighteningThresholds>\n'
            r'            <minimum>2</minimum>\n'
            r'        </brighteningThresholds>\n'
            r'    </ambientBrightnessChangeThresholdsIdle>\n'
            r'\2',
        ),
    'vendor/lib64/libssccalapi@2.0.so': blob_fixup()
        .sig_replace('A0 7F 00 94', '1F 20 03 D5')
        .sig_replace('94 7F 00 94', '1F 20 03 D5'),
    # Match Android 17 sizeof(android::GraphicBuffer) == 0xd30 (was 0x100 on API 32)
    # at every operator new() site feeding GraphicBuffer::GraphicBuffer().
    'vendor/lib64/camera/components/com.mi.node.tsskinbeautifier.so': blob_fixup()
        .sig_replace(
            'fa ba 40 f9 00 20 80 52 ff 7f 0b a9 6a 2c 00 94',
            'fa ba 40 f9 00 a6 81 52 ff 7f 0b a9 6a 2c 00 94',
        )
        .sig_replace(
            'da ba 40 f9 00 20 80 52 f5 5f 00 f9 4c 2c 00 94',
            'da ba 40 f9 00 a6 81 52 f5 5f 00 f9 4c 2c 00 94',
        ),
    'vendor/lib64/libcom.xiaomi.grallocutils.so': blob_fixup()
        .sig_replace(
            'f8 03 00 2a 00 20 80 52 f5 03 03 aa f6 03 02 2a',
            'f8 03 00 2a 00 a6 81 52 f5 03 03 aa f6 03 02 2a',
        )
        .sig_replace(
            'fa 03 00 2a 00 20 80 52 f5 03 05 aa f6 03 04 2a',
            'fa 03 00 2a 00 a6 81 52 f5 03 05 aa f6 03 04 2a',
        )
        .sig_replace(
            '7b 01 00 94 00 20 80 52 ff 0b 00 f9 40 01 00 94',
            '7b 01 00 94 00 a6 81 52 ff 0b 00 f9 40 01 00 94',
        ),
    'vendor/lib64/libcom.xiaomi.mawutils.so': blob_fixup()
        .sig_replace(
            'a8 02 40 b9 00 20 80 52 7f 02 00 f9 ff 23 02 29',
            'a8 02 40 b9 00 a6 81 52 7f 02 00 f9 ff 23 02 29',
        )
        .sig_replace(
            'f7 03 00 2a 00 20 80 52 f5 03 02 2a f6 03 01 2a',
            'f7 03 00 2a 00 a6 81 52 f5 03 02 2a f6 03 01 2a',
        ),
    'vendor/lib64/libmis_plugin_vidhance.so': blob_fixup()
        .sig_replace(
            '5f a0 00 94 00 20 80 52 51 a0 00 94 e1 03 19 aa',
            '5f a0 00 94 00 a6 81 52 51 a0 00 94 e1 03 19 aa',
        )
        .sig_replace(
            'b7 6a 00 94 00 20 80 52 a9 6a 00 94 48 ff ff b0',
            'b7 6a 00 94 00 a6 81 52 a9 6a 00 94 48 ff ff b0',
        )
        .sig_replace(
            'fa 03 00 2a 00 20 80 52 d0 68 00 94 e1 03 15 aa',
            'fa 03 00 2a 00 a6 81 52 d0 68 00 94 e1 03 15 aa',
        ),
    (
        'vendor/lib64/libTrueSight.so',
        'vendor/lib64/libalhLDC.so',
    ): blob_fixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_lock')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock'),
    'vendor/lib64/libalLDC.so': blob_fixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_lock')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock')
        .call(rename_snpe_cxxabi_symbols, need_tmp_dir=False)
        .add_needed('libsnpe_cxxabi_shim.so'),
}

module = ExtractUtilsModule(
    'marble',
    'xiaomi',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
    add_firmware_proprietary_file=True,
)

if __name__ == '__main__':
    utils = ExtractUtils.device_with_common(
        module, 'sm8450-common', module.vendor
    )
    utils.run()
