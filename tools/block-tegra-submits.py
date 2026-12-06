#!/usr/bin/env python3
"""Run a diagnostic command with Tegra channel-submit ioctls denied by the kernel."""

import ctypes as C
import errno
import os
import sys


class Argument(C.Structure):
    _fields_ = [("arg", C.c_uint), ("op", C.c_int), ("datum_a", C.c_uint64), ("datum_b", C.c_uint64)]


def block_submits():
    seccomp = C.CDLL("libseccomp.so.2", use_errno=True)
    seccomp.seccomp_init.argtypes = [C.c_uint32]
    seccomp.seccomp_init.restype = C.c_void_p
    seccomp.seccomp_release.argtypes = [C.c_void_p]
    seccomp.seccomp_syscall_resolve_name.argtypes = [C.c_char_p]
    seccomp.seccomp_rule_add_array.argtypes = [C.c_void_p, C.c_uint32, C.c_int, C.c_uint, C.POINTER(Argument)]
    seccomp.seccomp_load.argtypes = [C.c_void_p]
    ioctl_number = seccomp.seccomp_syscall_resolve_name(b"ioctl")
    if ioctl_number < 0:
        raise RuntimeError("libseccomp cannot resolve ioctl on this architecture")

    allow = 0x7fff0000
    cancel = 0x00050000 | errno.ECANCELED
    masked_equal = 7
    context = seccomp.seccomp_init(allow)
    if not context:
        raise RuntimeError("cannot initialize the DRM submission filter")
    try:
        # Match the DRM type and command even when the request structure
        # changes size. Block both legacy submit and current channel submit.
        for command in (0x6448, 0x6454):
            comparison = Argument(1, masked_equal, 0xffff, command)
            result = seccomp.seccomp_rule_add_array(context, cancel, ioctl_number, 1, C.byref(comparison))
            if result < 0:
                raise OSError(-result, os.strerror(-result))
        result = seccomp.seccomp_load(context)
        if result < 0:
            raise OSError(-result, os.strerror(-result))
    finally:
        seccomp.seccomp_release(context)

    # No hardware access. Check the loaded kernel rule with an invalid fd.
    ioctl = C.CDLL(None, use_errno=True).ioctl
    ioctl.argtypes = [C.c_int, C.c_ulong, C.c_void_p]
    for request in (0x6448, 0xc0406454, 0xc0486454):
        if ioctl(-1, request, None) != -1 or C.get_errno() != errno.ECANCELED:
            raise RuntimeError("kernel filter did not block the submit ioctl")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: block-tegra-submits.py COMMAND [ARGUMENT ...]")
    block_submits()
    os.execvp(sys.argv[1], sys.argv[1:])
