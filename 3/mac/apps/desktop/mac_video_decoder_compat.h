#pragma once

#include <gst/gst.h>

namespace vtrpon {

// VideoToolbox interprets RGB JPEG components as YCbCr on the tested macOS
// runtime. jpegparse supplies the color-space/sampling fields before decoding.
// Reject only that combination; ordinary YCbCr JPEG and other video codecs
// keep their existing hardware/software selection policy.
inline int selectMacVideoDecoder(GstElement *, GstPad *, GstCaps *caps,
                                 GstElementFactory *factory, gpointer) {
#ifdef __APPLE__
  const auto *name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
  if (g_strcmp0(name, "vtdec") == 0 || g_strcmp0(name, "vtdec_hw") == 0) {
    for (guint i = 0; caps && i < gst_caps_get_size(caps); ++i) {
      const auto *structure = gst_caps_get_structure(caps, i);
      if (gst_structure_has_name(structure, "image/jpeg") &&
          (g_strcmp0(gst_structure_get_string(structure, "sampling"), "RGB") == 0 ||
           g_strcmp0(gst_structure_get_string(structure, "colorspace"), "sRGB") == 0))
        return 2; // GstAutoplugSelectResult::SKIP
    }
  }
#else
  (void)caps; (void)factory;
#endif
  return 0; // GstAutoplugSelectResult::TRY
}

inline void attachMacDecoderSelection(GstElement *element) {
#ifdef __APPLE__
  if (!g_signal_lookup("autoplug-select", G_OBJECT_TYPE(element)) ||
      g_object_get_data(G_OBJECT(element), "vtrpon-jpeg-selection")) return;
  g_signal_connect(element, "autoplug-select", G_CALLBACK(selectMacVideoDecoder), nullptr);
  g_object_set_data(G_OBJECT(element), "vtrpon-jpeg-selection", GINT_TO_POINTER(1));
#else
  (void)element;
#endif
}

inline void configureMacVideoDecoderCompatibility(GstElement *root) {
#ifdef __APPLE__
  if (!root || !GST_IS_BIN(root) ||
      g_object_get_data(G_OBJECT(root), "vtrpon-jpeg-compatibility")) return;
  attachMacDecoderSelection(root);
  g_signal_connect(root, "deep-element-added", G_CALLBACK(+[](GstBin *, GstBin *,
      GstElement *element, gpointer) { attachMacDecoderSelection(element); }), nullptr);
  g_object_set_data(G_OBJECT(root), "vtrpon-jpeg-compatibility", GINT_TO_POINTER(1));
#else
  (void)root;
#endif
}

} // namespace vtrpon
