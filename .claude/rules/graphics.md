---
paths:
  - "src/render/**"
  - "src/scene/**"
  - "assets/shaders/**"
  - "docs/research/**"
---

# Designing graphics

- **For typical GPUs, not the user's RTX 5080:** expensive features are optional settings with a fallback; ray tracing sits behind `RenderSettings::rayTracing`, off by default. Say what a feature costs on a typical card, and judge it with ray tracing off.
- **Emergent lighting:** automatic, level-agnostic mechanisms over anything a level designer must place or tune; hand-placed options only as fallbacks, and said so.
