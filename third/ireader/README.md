# vendored ireader subset

This directory contains the subset of ireader code required by this demo.
It was copied from the user-provided SimpleMediaServer reference package.

Upstream projects:

- https://github.com/ireader/media-server
- https://github.com/ireader/avcodec

See `licenses/` for the upstream MIT licenses.

`libsip/`, `sdk/` and `libhttp/*/http-header-expires.*` were copied unmodified from upstream:

- https://github.com/ireader/media-server `c0463893bc509e65bea9f4f76be68c1f89ccdfcf` (`libsip/include`, `libsip/src`)
- https://github.com/ireader/sdk `e84a3d1a91cacdd8dedbbc931a2886b99bec4846` (the headers and sources libsip needs, and `libhttp/*/http-header-expires.*`)
