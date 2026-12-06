/* A float-precision input through each pen filter node keeps more than 8-bit precision on raster.
 * Usage: raster-f16-filters. Exit 0 when every node and the pen graph keep F16; 1 otherwise. */
#include "cfsk.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { SIZE = 8, BLEND_SRC_IN = 5, CHANNEL_R = 0, CHANNEL_G = 1 };
/* Each channel sits half-way between two 8-bit levels: 8-bit storage is off by 0.5/255. */
static const float LEVELS[3] = {27.5f / 255, 16.5f / 255, 69.5f / 255};
/* F16 holds these within 2^-12; anything above a quarter level means an 8-bit step. */
static const float TOLERANCE = 0.25f / 255;
static int errors;

static void check_status(cfsk_status status, const char* call, int line) {
    if (status != CFSK_OK) {
        fprintf(stderr, "FAIL line %d: %s status=%d\n", line, call, status);
        ++errors;
    }
}
#define OK(call) check_status((call), #call, __LINE__)

typedef enum { DISPLACEMENT, SHADER, BLEND, PEN_GRAPH, COLOR_FILTER_CONTROL } node_kind;
static const char* const NAMES[] = {"displacement", "shader", "blend", "pen-graph", "color-filter-control"};

static cfsk_image_filter* make_filter(node_kind kind, const cfsk_shader* ink) {
    cfsk_image_filter* filter = NULL;
    cfsk_image_filter* field = NULL;
    cfsk_image_filter* pigment = NULL;
    cfsk_color_filter* identity = NULL;
    static const float IDENTITY[20] = {1,0,0,0,0, 0,1,0,0,0, 0,0,1,0,0, 0,0,0,1,0};
    switch (kind) {
    case DISPLACEMENT: /* The identity layer every solid pen draws through. */
        OK(cfsk_image_filter_displacement(CHANNEL_R, CHANNEL_G, 0, NULL, NULL, NULL, &filter));
        break;
    case SHADER: /* A grain or warp field node; it replaces the source. */
        OK(cfsk_image_filter_shader(ink, 0, NULL, &filter));
        break;
    case BLEND: /* The pigment node: source in source. */
        OK(cfsk_image_filter_blend(BLEND_SRC_IN, NULL, NULL, NULL, &filter));
        break;
    case PEN_GRAPH: /* Textured pen: displace (field in source) by a field, scale 0. */
        OK(cfsk_image_filter_shader(ink, 0, NULL, &field));
        OK(cfsk_image_filter_blend(BLEND_SRC_IN, field, NULL, NULL, &pigment));
        OK(cfsk_image_filter_displacement(CHANNEL_R, CHANNEL_G, 0, field, pigment, NULL, &filter));
        cfsk_image_filter_destroy(field);
        cfsk_image_filter_destroy(pigment);
        break;
    case COLOR_FILTER_CONTROL: /* Already raster-F16 at the pin: proves the readback itself. */
        OK(cfsk_color_filter_matrix(IDENTITY, &identity));
        OK(cfsk_image_filter_color_filter(identity, NULL, NULL, &filter));
        cfsk_color_filter_destroy(identity);
        break;
    }
    return filter;
}

/* Draws the ink rect through the node into a scratch-like surface and returns the worst error. */
static float run(node_kind kind, uint32_t color_type, float out[4]) {
    cfsk_color_space* srgb = NULL;
    cfsk_surface* surface = NULL;
    cfsk_canvas* canvas = NULL;
    cfsk_paint* paint = NULL;
    cfsk_shader* ink = NULL;
    const cfsk_color color = {LEVELS[0], LEVELS[1], LEVELS[2], 1};
    OK(cfsk_color_space_srgb(0, &srgb));
    /* The engine's ink scratch: premultiplied, sRGB tag, numerically linear content. */
    cfsk_image_info info = {SIZE, SIZE, color_type, CFSK_ALPHA_PREMUL, srgb};
    OK(cfsk_surface_make_raster(&info, &surface));
    OK(cfsk_surface_get_canvas(surface, &canvas));
    OK(cfsk_canvas_clear(canvas, (cfsk_color){0, 0, 0, 0}, NULL));
    OK(cfsk_shader_color(color, srgb, &ink));
    OK(cfsk_paint_make(&paint));
    OK(cfsk_paint_set_color(paint, color, srgb));
    cfsk_image_filter* filter = make_filter(kind, ink);
    OK(cfsk_paint_set_image_filter(paint, filter));
    OK(cfsk_canvas_draw_rect(canvas, (cfsk_rect){0, 0, SIZE, SIZE}, paint));
    float pixel[4] = {0};
    cfsk_image_info read = {1, 1, CFSK_COLOR_RGBA_F32, CFSK_ALPHA_PREMUL, srgb};
    OK(cfsk_surface_read_pixels(surface, &read, SIZE / 2, SIZE / 2, pixel, sizeof(pixel), sizeof(pixel)));
    float worst = fabsf(pixel[3] - 1);
    for (int c = 0; c < 3; ++c) worst = fmaxf(worst, fabsf(pixel[c] - LEVELS[c]));
    memcpy(out, pixel, sizeof(pixel));
    cfsk_image_filter_destroy(filter);
    cfsk_paint_destroy(paint);
    cfsk_shader_destroy(ink);
    cfsk_surface_destroy(surface);
    cfsk_color_space_destroy(srgb);
    return worst;
}

int main(void) {
    int failed = 0;
    for (int kind = DISPLACEMENT; kind <= COLOR_FILTER_CONTROL; ++kind) {
        float f16[4], n32[4];
        const float error = run((node_kind)kind, CFSK_COLOR_RGBA_F16, f16);
        /* The same node on an 8-bit target must still round to the 8-bit level: the control. */
        const float rounded = run((node_kind)kind, CFSK_COLOR_RGBA_8888, n32);
        const int pass = error <= TOLERANCE && rounded > TOLERANCE;
        failed += !pass;
        printf("RASTER_F16 %-20s %s f16=(%.6f,%.6f,%.6f,%.6f) error=%.3f/255 rgba8888 error=%.3f/255\n",
               NAMES[kind], pass ? "PASS" : "FAIL", f16[0], f16[1], f16[2], f16[3],
               error * 255, rounded * 255);
    }
    printf("RASTER_F16_FILTERS %s nodes=%d failed=%d errors=%d\n",
           failed || errors ? "FAIL" : "PASS", COLOR_FILTER_CONTROL + 1, failed, errors);
    return failed || errors ? 1 : 0;
}
