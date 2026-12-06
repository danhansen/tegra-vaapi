#!/usr/bin/env python3
"""Check VA profiles, entrypoints and render-target masks without submitting work."""

import argparse
from ctypes import CDLL, POINTER, Structure, byref, c_int, c_uint, c_void_p
import os
from pathlib import Path


PROFILES = {
    "hevc12": {23: 0x1000},  # HEVC Main12/P012.
    "mpeg2": {1: 0x0001},  # MPEG-2 Main/NV12.
    "mpeg4": {2: 0x0001, 3: 0x0001},  # Simple and Advanced Simple/NV12.
    "vp8": {14: 0x0001},
    "vp9": {19: 0x0001, 21: 0x0100},  # VP9 Profile 0/NV12 and Profile 2/P010.
    "unsupported-encode": {
        18: 0x1000,               # HEVC Main10 with P012 input.
        19: 0x0100,               # VP9 Profile 0 with P010 input.
        1: 0, 2: 0, 3: 0,        # MPEG-2 Main and MPEG-4 Part 2.
        14: 0, 21: 0, 23: 0,      # VP8, VP9 Profile 2, HEVC Main12.
        24: 0, 25: 0, 28: 0,      # HEVC Main 422 10/12 and Main 444 12.
        32: 0,                    # AV1 Profile 0.
    },
    "unsupported": {
        20: 0, 22: 0,              # VP9 Profile 1 and 3.
        24: 0, 25: 0, 28: 0,       # HEVC Main 422 10/12 and Main 444 12.
        32: 0,                     # AV1 Profile 0.
    },
}
VLD = 1
ENC_SLICE = 6
UNSUPPORTED_PROFILE = 0x0C
UNSUPPORTED_ENTRYPOINT = 0x0D
UNSUPPORTED_RT_FORMAT = 0x0E
INVALID_PARAMETER = 0x12


class Attribute(Structure):
    _fields_ = [("type", c_int), ("value", c_uint)]


def check_empty_picture(va, display, config, target):
    surface = c_uint()
    status = va.vaCreateSurfaces(display, target, 320, 240, byref(surface), 1, None, 0)
    if status:
        raise RuntimeError(f"could not create VA surface: {status:#x}")
    try:
        context = c_uint()
        status = va.vaCreateContext(display, config, 320, 240, 1, byref(surface), 1, byref(context))
        if status:
            raise RuntimeError(f"could not create VA context: {status:#x}")
        try:
            # EndPicture rejects incomplete uploads and clears BeginPicture
            # state, so the same surface is still admissible on retry.
            for _ in range(2):
                if va.vaBeginPicture(display, context, surface):
                    raise RuntimeError("VA BeginPicture failed")
                if va.vaEndPicture(display, context) != INVALID_PARAMETER:
                    raise RuntimeError("VA accepted an empty picture")
        finally:
            va.vaDestroyContext(display, context)
    finally:
        va.vaDestroySurfaces(display, byref(surface), 1)


def check_unsupported_encode(va, display, profiles):
    for profile, target in PROFILES["unsupported-encode"].items():
        config = c_uint()
        attrs = Attribute(0, target) if target else None
        expected = (UNSUPPORTED_RT_FORMAT if target else
                    UNSUPPORTED_ENTRYPOINT if profile in profiles else UNSUPPORTED_PROFILE)
        status = va.vaCreateConfig(display, profile, ENC_SLICE, byref(attrs) if attrs else None,
                                   int(attrs is not None), byref(config))
        if status == 0:
            va.vaDestroyConfig(display, config)
        if status != expected:
            raise RuntimeError(f"encode profile {profile}, RT format {target:#x}: expected {expected:#x}, got {status:#x}")
    print("VA rejected unsupported encode profiles and render-target formats")


def configure(driver, device, enabled, codec, p012):
    os.environ.update(LIBVA_DRIVER_NAME="tegra_direct", LIBVA_DRIVERS_PATH=str(driver.resolve()))
    va = CDLL("libva.so.2")
    drm = CDLL("libva-drm.so.2")
    drm.vaGetDisplayDRM.argtypes = [c_int]
    drm.vaGetDisplayDRM.restype = c_void_p
    va.vaInitialize.argtypes = [c_void_p, POINTER(c_int), POINTER(c_int)]
    va.vaTerminate.argtypes = [c_void_p]
    va.vaMaxNumProfiles.argtypes = [c_void_p]
    va.vaQueryConfigProfiles.argtypes = [c_void_p, POINTER(c_int), POINTER(c_int)]
    va.vaGetConfigAttributes.argtypes = [c_void_p, c_int, c_int, POINTER(Attribute), c_int]
    va.vaCreateConfig.argtypes = [c_void_p, c_int, c_int, POINTER(Attribute), c_int, POINTER(c_uint)]
    va.vaDestroyConfig.argtypes = [c_void_p, c_uint]
    va.vaCreateSurfaces.argtypes = [c_void_p, c_uint, c_uint, c_uint, POINTER(c_uint), c_uint, c_void_p, c_uint]
    va.vaDestroySurfaces.argtypes = [c_void_p, POINTER(c_uint), c_int]
    va.vaCreateContext.argtypes = [c_void_p, c_uint, c_int, c_int, c_int, POINTER(c_uint), c_int, POINTER(c_uint)]
    va.vaDestroyContext.argtypes = [c_void_p, c_uint]
    va.vaBeginPicture.argtypes = [c_void_p, c_uint, c_uint]
    va.vaEndPicture.argtypes = [c_void_p, c_uint]

    fd = os.open(device, os.O_RDWR | os.O_CLOEXEC)
    display = drm.vaGetDisplayDRM(fd)
    initialized = False
    try:
        major, minor = c_int(), c_int()
        if not display or va.vaInitialize(display, byref(major), byref(minor)):
            raise RuntimeError("Tegra VA display initialization failed")
        initialized = True
        count = c_int()
        profiles = (c_int * va.vaMaxNumProfiles(display))()
        if va.vaQueryConfigProfiles(display, profiles, byref(count)):
            raise RuntimeError("VA profile query failed")
        if codec == "unsupported-encode":
            check_unsupported_encode(va, display, profiles[:count.value])
            return
        formats = dict(PROFILES[codec])
        if codec == "vp9" and p012:
            formats[21] |= 0x1000
        for profile, target in formats.items():
            # Profile 0 can still appear for encoding when VLD is disabled.
            encode = codec == "vp9" and profile == 19 and not va.vaGetConfigAttributes(
                display, profile, ENC_SLICE, byref(Attribute(0, 0)), 1)
            missing_status = UNSUPPORTED_ENTRYPOINT if encode else UNSUPPORTED_PROFILE
            if (profile in profiles[:count.value]) != (enabled or encode):
                raise RuntimeError(f"unexpected VA exposure for profile {profile}")
            attribute = Attribute(0, 0)  # VAConfigAttribRTFormat.
            status = va.vaGetConfigAttributes(display, profile, VLD, byref(attribute), 1)
            if enabled and (status or attribute.value != target):
                raise RuntimeError(f"wrong VA render-target format for profile {profile}")
            if not enabled and status != missing_status:
                raise RuntimeError(f"driver accepted unsupported profile {profile}")
            config = c_uint()
            status = va.vaCreateConfig(display, profile, VLD, None, 0, byref(config))
            if enabled:
                if status:
                    raise RuntimeError(f"could not create VA config for profile {profile}")
                try:
                    for single_format in (0x0001, 0x0100, 0x1000):
                        if target & single_format:
                            check_empty_picture(va, display, config, single_format)
                finally:
                    va.vaDestroyConfig(display, config)
            elif status != missing_status:
                raise RuntimeError(f"driver created unsupported profile {profile}")
    finally:
        if initialized:
            va.vaTerminate(display)
        os.close(fd)
    labels = (name for bit, name in ((0x0001, "NV12"), (0x0100, "P010"), (0x1000, "P012"))
              if any(mask & bit for mask in formats.values()))
    active = "enabled with " + "/".join(labels)
    if codec == "unsupported":
        print("VA rejects VP9 Profile 1/3, HEVC Main 422 10/12 and Main 444 12, and AV1 Profile 0")
    else:
        print(f"VA {codec.upper()} decode profiles {active if enabled else 'disabled'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver_directory", type=Path)
    parser.add_argument("expected", choices=("on", "off"))
    parser.add_argument("--device", default="/dev/dri/renderD128")
    parser.add_argument("--codec", choices=tuple(PROFILES), default="vp9")
    parser.add_argument("--p012", action="store_true", help="expect P012 in the VP9 Profile 2 format mask")
    args = parser.parse_args()
    if args.codec.startswith("unsupported") and args.expected != "off":
        parser.error("unsupported profiles can only be checked for absence")
    configure(args.driver_directory, args.device, args.expected == "on", args.codec, args.p012)


if __name__ == "__main__":
    main()
