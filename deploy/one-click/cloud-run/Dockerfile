FROM ghcr.io/datazoode/flapi:latest

COPY config/ /app/config/

ENV FLAPI_CONFIG=/app/config/flapi.yaml \
    FLAPI_HOST=0.0.0.0 \
    FLAPI_PORT=8080 \
    FLAPI_EXTENSIONS_OFFLINE=1 \
    FLAPI_EXTERNAL_ACCESS_FLOOR=restricted

EXPOSE 8080
