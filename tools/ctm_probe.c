/*
 * Minimal probe for hyprland-ctm-control-v1.
 *
 * Modes:
 *   ctm_probe --bind-only       bind the CTM manager, report blocked, change nothing
 *   ctm_probe identity          apply identity for a moment
 *   ctm_probe temp <K> [secs]   apply a Kelvin matrix for a moment
 *
 * The protocol definition is hand-written from hyprland-ctm-control-v1:
 * set_ctm_for_output(wl_output, fixed x9), commit(), destroy(); blocked() v2.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

struct ctm_listener {
    void (*blocked)(void *data, void *manager);
};

static const struct wl_interface hyprland_ctm_control_manager_v1_interface;

static const struct wl_interface *ctm_set_types[] = {
    &wl_output_interface, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static const struct wl_message ctm_requests[] = {
    { "set_ctm_for_output", "o" "fffffffff", ctm_set_types },
    { "commit", "", NULL },
    { "destroy", "", NULL },
};

static const struct wl_message ctm_events[] = {
    { "blocked", "", NULL },
};

static const struct wl_interface hyprland_ctm_control_manager_v1_interface = {
    "hyprland_ctm_control_manager_v1",
    2,
    3,
    ctm_requests,
    1,
    ctm_events,
};

struct probe_state {
    struct wl_display *display;
    struct wl_registry *registry;
    void *ctm;
    uint32_t ctm_version;
    int blocked;
    struct wl_output *outputs[32];
    int output_count;
};

static void ctm_blocked(void *data, void *manager) {
    (void)manager;
    struct probe_state *state = data;
    state->blocked = 1;
    fprintf(stderr, "blocked: another CTM manager is running\n");
}

static const struct ctm_listener ctm_listener = {
    .blocked = ctm_blocked,
};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t physical_width, int32_t physical_height, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
    (void)data;
    (void)output;
    (void)x;
    (void)y;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width,
                        int32_t height, int32_t refresh) {
    (void)data;
    (void)output;
    (void)flags;
    (void)width;
    (void)height;
    (void)refresh;
}

static void output_done(void *data, struct wl_output *output) {
    (void)data;
    (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor) {
    (void)data;
    (void)output;
    (void)factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
    struct probe_state *state = data;

    if (strcmp(interface, "hyprland_ctm_control_manager_v1") == 0) {
        uint32_t target = version < 2 ? version : 2;
        state->ctm = wl_registry_bind(registry, name, &hyprland_ctm_control_manager_v1_interface,
                                      target);
        state->ctm_version = target;
        if (target >= 2)
            wl_proxy_add_listener(state->ctm, (void (**)(void))&ctm_listener, state);
        fprintf(stderr, "bound CTM manager v%u (advertised v%u)\n", target, version);
        return;
    }

    if (strcmp(interface, "wl_output") == 0) {
        if (state->output_count >= 32)
            return;
        struct wl_output *output = wl_registry_bind(registry, name, &wl_output_interface, 3);
        wl_output_add_listener(output, &output_listener, state);
        state->outputs[state->output_count++] = output;
        fprintf(stderr, "bound output %u\n", name);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void matrix_for_kelvin(float kelvin, double matrix[9]) {
    double r = 1.0, g = 1.0, b = 1.0;
    double temp = kelvin / 100.0;

    if (temp <= 66.0) {
        r = 255.0;
        g = 99.4708025861 * log(temp) - 161.1195681661;
        if (g < 0.0)
            g = 0.0;
        if (g > 255.0)
            g = 255.0;
        if (temp <= 19.0) {
            b = 0.0;
        } else {
            b = log(temp - 10.0) * 138.5177312231 - 305.0447927307;
            if (b < 0.0)
                b = 0.0;
            if (b > 255.0)
                b = 255.0;
        }
    } else {
        r = 329.698727446 * pow(temp - 60.0, -0.1332047592);
        g = 288.1221695283 * pow(temp - 60.0, -0.0755148492);
        b = 255.0;
        if (r < 0.0)
            r = 0.0;
        if (r > 255.0)
            r = 255.0;
        if (g < 0.0)
            g = 0.0;
        if (g > 255.0)
            g = 255.0;
    }

    matrix[0] = r / 255.0;
    matrix[1] = 0.0;
    matrix[2] = 0.0;
    matrix[3] = 0.0;
    matrix[4] = g / 255.0;
    matrix[5] = 0.0;
    matrix[6] = 0.0;
    matrix[7] = 0.0;
    matrix[8] = b / 255.0;
}

static int flush_ctm(struct probe_state *state) {
    if (wl_display_flush(state->display) < 0) {
        fprintf(stderr, "wl_display_flush: %s\n", strerror(errno));
        return 0;
    }
    if (wl_display_roundtrip(state->display) < 0) {
        fprintf(stderr, "protocol error: %s\n", strerror(errno));
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    struct probe_state state = {0};
    int bind_only = 0;
    int identity = 0;
    int seconds = 0;
    double kelvin = 0.0;

    if (argc > 1 && strcmp(argv[1], "--bind-only") == 0) {
        bind_only = 1;
    } else if (argc > 1 && strcmp(argv[1], "identity") == 0) {
        identity = 1;
        seconds = argc > 2 ? atoi(argv[2]) : 1;
    } else if (argc > 2 && strcmp(argv[1], "temp") == 0) {
        kelvin = atof(argv[2]);
        seconds = argc > 3 ? atoi(argv[3]) : 2;
        if (kelvin < 1000.0 || kelvin > 20000.0) {
            fprintf(stderr, "temperature out of range\n");
            return 2;
        }
    } else {
        fprintf(stderr, "usage: %s --bind-only | identity [secs] | temp <K> [secs]\n", argv[0]);
        return 2;
    }

    state.display = wl_display_connect(NULL);
    if (!state.display) {
        fprintf(stderr, "could not connect to Wayland\n");
        return 1;
    }

    state.registry = wl_display_get_registry(state.display);
    wl_registry_add_listener(state.registry, &registry_listener, &state);
    wl_display_roundtrip(state.display);
    wl_display_roundtrip(state.display);

    if (!state.ctm) {
        fprintf(stderr, "hyprland-ctm-control-v1 is not available\n");
        return 1;
    }

    if (state.blocked) {
        fprintf(stderr, "CTM manager blocked; stop the other manager first\n");
        return 2;
    }

    if (bind_only) {
        fprintf(stderr, "bind-only: ok, outputs=%d\n", state.output_count);
        return 0;
    }

    double matrix[9] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
    if (!identity)
        matrix_for_kelvin((float)kelvin, matrix);

    fprintf(stderr, "applying %s %.0fK to %d output(s)\n", identity ? "identity" : "temperature",
            kelvin, state.output_count);

    for (int i = 0; i < state.output_count; i++) {
        wl_proxy_marshal_flags(state.ctm, 0, NULL, state.ctm_version, 0, state.outputs[i],
                               wl_fixed_from_double(matrix[0]), wl_fixed_from_double(matrix[1]),
                               wl_fixed_from_double(matrix[2]), wl_fixed_from_double(matrix[3]),
                               wl_fixed_from_double(matrix[4]), wl_fixed_from_double(matrix[5]),
                               wl_fixed_from_double(matrix[6]), wl_fixed_from_double(matrix[7]),
                               wl_fixed_from_double(matrix[8]));
    }
    wl_proxy_marshal_flags(state.ctm, 1, NULL, state.ctm_version, 0);

    if (!flush_ctm(&state))
        return 1;

    if (seconds > 0)
        sleep((unsigned)seconds);

    return 0;
}
