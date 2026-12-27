/*
 * SPDX-FileCopyrightText: 2026 Phosphor Works Team
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * Keeps libvulkan_radeon.so of Mesa loaded until a program ends. Only the
 * tests of a build with the address sanitizer preload it (CMakeLists.txt).
 *
 * The driver allocates 256 bytes one time in each process and never frees them.
 * The Vulkan loader unloads the driver with the last instance, and the leak
 * check runs at the end of the program. The pointer to the memory is gone then,
 * so the check reports a leak. A suppression cannot name the driver: the report
 * shows "<unknown module>" for a library that is not loaded.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stddef.h>
#include <string.h>

int dlclose(void* handle)
{
    static const char driver[] = "/libvulkan_radeon.so";
    struct link_map* module = NULL;
    if (handle && dlinfo(handle, RTLD_DI_LINKMAP, &module) == 0 && module && module->l_name) {
        const size_t name = strlen(module->l_name);
        const size_t end = sizeof driver - 1;
        if (name >= end && strcmp(module->l_name + name - end, driver) == 0)
            return 0;
    }
    int (*next)(void*) = NULL;
    *(void**)&next = dlsym(RTLD_NEXT, "dlclose");
    return next ? next(handle) : -1;
}
