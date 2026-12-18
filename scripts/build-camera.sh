#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."
out=build/camera/ISP.mediacapture
mkdir -p build/camera
# cameracaptured loads Core Media, CMCapture and CMCaptureDevice before the ISP factory.
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=16.0 -O2 \
    -dynamiclib -Wl,-not_for_dyld_shared_cache -fno-objc-arc -fno-objc-msgsend-selector-stubs -framework Foundation -framework CoreMedia -framework CoreVideo \
    -framework Accelerate -framework CoreFoundation -framework VideoToolbox -Wl,-U,_BWCMSampleBufferCreateCopyWithNewPixelBuffer \
    -Wl,-U,_CMBaseObjectGetDerivedStorage,-U,_CMDerivedObjectCreate \
    -Wl,-U,_FigCaptureDeviceGetClassID,-U,_FigCaptureStreamGetClassID \
    -Wl,-install_name,/System/Library/MediaCapture/ISP.mediacapture \
    guest/camera/provider.m guest/camera/preview-layer.m guest/camera/encoder.m -o "$out"
codesign -fs - "$out"
