# Slim chat server for Railway (no whisper: the Nokia cannot record audio).
FROM golang:1.22-alpine AS build
WORKDIR /src
COPY go.mod main.go ./
RUN CGO_ENABLED=0 go build -o /server main.go

FROM alpine:3.20
COPY --from=build /server /server
EXPOSE 8080
ENV PORT=8080
ENTRYPOINT ["/server"]
