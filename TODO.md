# RinOS Ladybird Port TODO

## Remaining implementation

- Complete `PainterAquamarine` support for image filters, compositing
  operators, shader paints, stroke caps/joins/dashes, blur, and non-rectangular
  clipping. Keep unsupported operations from being advertised or reported as
  successful until their rendering semantics are implemented.
- Implement exact concave and self-intersecting path operations and
  multi-contour boolean geometry without bounding-box approximations.
- Implement color-space handling beyond sRGB, including conversion and
  metadata behavior at bitmap and painting boundaries.
- Implement non-Gregorian calendars and the remaining `DurationFormat`
  styles required by the Web Intl surface.
- Replace hard-coded Unicode character-property tables with the required
  Unicode property data and lookup behavior.
- Integrate the WebEngine with RinOS services and networking, including the
  `workerd` boundary.
- Integrate the RinOS cross-compilation configuration and browser products
  into the build and image pipelines.

## Target acceptance

- Verify implemented drawing, path, color, and Intl behavior through the
  Browser/WebContent path on IA-32 and x86_64; leave unsupported semantics
  unchecked until the target behavior is accepted.
- Verify WebEngine service startup, network/TLS, and image integration in the
  signed RinOS browser product.
