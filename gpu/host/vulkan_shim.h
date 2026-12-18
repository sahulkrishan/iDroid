// SPDX-License-Identifier: GPL-3.0-or-later
// Hidden device extension filter shared by vulkan_shim.c and tests/host/vulkanshimtest.c.

#ifndef IDROID_VULKAN_SHIM_H
#define IDROID_VULKAN_SHIM_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HIDDEN_EXTENSION_MAX 16
#define HIDDEN_EXTENSION_NAME_MAX 256
static char hidden_extensions[HIDDEN_EXTENSION_MAX][HIDDEN_EXTENSION_NAME_MAX];
static int hidden_extension_count;

static void add_hidden_extension(const char* name, size_t len) {
    while (len > 0 && (*name == ' ' || *name == '\t')) {
        name++;
        len--;
    }
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '\t')) len--;
    if (len == 0) return;
    if (len >= HIDDEN_EXTENSION_NAME_MAX) {
        fprintf(stderr, "libidroid_vulkan: hidden extension name too long: %.*s\n",
                (int)len, name);
        return;
    }
    for (int i = 0; i < hidden_extension_count; i++) {
        if (strlen(hidden_extensions[i]) == len &&
            strncmp(hidden_extensions[i], name, len) == 0) return;
    }
    if (hidden_extension_count >= HIDDEN_EXTENSION_MAX) {
        fprintf(stderr, "libidroid_vulkan: too many hidden extensions; ignoring %.*s\n",
                (int)len, name);
        return;
    }
    memcpy(hidden_extensions[hidden_extension_count], name, len);
    hidden_extensions[hidden_extension_count][len] = '\0';
    hidden_extension_count++;
}

static void load_hidden_extensions(int default_feedback_loop) {
    // Defaults take their entries first so a long custom list cannot drop them.
    const char* feedback = getenv("IDROID_VULKAN_HIDE_FEEDBACK_LOOP");
    int hide_feedback = default_feedback_loop;
    if (feedback) hide_feedback = feedback[0] != '\0' && strcmp(feedback, "0") != 0;
    if (hide_feedback) {
        add_hidden_extension("VK_EXT_attachment_feedback_loop_layout",
                             strlen("VK_EXT_attachment_feedback_loop_layout"));
        add_hidden_extension("VK_EXT_attachment_feedback_loop_dynamic_state",
                             strlen("VK_EXT_attachment_feedback_loop_dynamic_state"));
    }
    const char* list = getenv("IDROID_VULKAN_HIDE_EXTENSIONS");
    if (list) {
        for (const char* p = list; *p;) {
            const char* comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            add_hidden_extension(p, len);
            if (!comma) break;
            p = comma + 1;
        }
    }
}

static int is_hidden_extension(const char* name) {
    for (int i = 0; i < hidden_extension_count; i++) {
        if (strcmp(hidden_extensions[i], name) == 0) return 1;
    }
    return 0;
}

#endif
