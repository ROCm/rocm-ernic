# Copyright (c) Advanced Micro Devices, Inc. All rights reserved.
#
# SPDX-License-Identifier: MIT

"""Errors shared by the driver modules.

In its own module so that :mod:`ernic.eth` and :mod:`ernic.ionic` can both
raise it without importing each other.
"""


class DeviceError(Exception):
    """The device refused a command or never answered one."""
