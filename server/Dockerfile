# syntax=docker/dockerfile:1

ARG GO_VERSION=1.24

FROM golang:${GO_VERSION}-alpine AS build
WORKDIR /src
COPY go.mod ./
# COPY go.sum ./   # enable once the module has dependencies
RUN go mod download
COPY . .
ARG VERSION=dev
RUN CGO_ENABLED=0 go build -trimpath \
      -ldflags "-s -w -X main.version=${VERSION}" \
      -o /out/reacollab-server ./cmd/reacollab-server \
 && mkdir -p /out/data

FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /out/reacollab-server /usr/local/bin/reacollab-server
# Pre-create /data owned by the nonroot user so named volumes are writable.
COPY --from=build --chown=65532:65532 /out/data /data
ENV REACOLLAB_LISTEN=:8740 \
    REACOLLAB_DATA_DIR=/data
VOLUME ["/data"]
EXPOSE 8740
USER nonroot:nonroot
HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
  CMD ["/usr/local/bin/reacollab-server", "healthcheck"]
ENTRYPOINT ["/usr/local/bin/reacollab-server"]
