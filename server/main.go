// AIKON-VXP server: raw TCP (no HTTP, no TLS) so a Nokia 210 can talk to it.
//
// First line from the phone decides what happens:
//   "V <n>\n" + n bytes of AMR audio -> transcribed with whisper.cpp, text reply
//   "Q <text>\n"                      -> chat message (no AI connected yet)
//   "GET ..."                         -> tiny HTTP pong, for a browser check
// The server replies with plain ASCII and closes the connection.
package main

import (
	"bufio"
	"context"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const maxAudio = 400000

func env(k, d string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return d
}

var (
	whisperBin = env("WHISPER_BIN", "/opt/whisper/whisper-cli")
	whisperMdl = env("WHISPER_MODEL", "/opt/whisper/ggml-tiny.bin")
	ffmpegBin  = env("FFMPEG_BIN", "ffmpeg")
)

// asciiOnly keeps printable ASCII so the phone's font can draw it.
func asciiOnly(s string) string {
	var b strings.Builder
	for _, r := range strings.Join(strings.Fields(s), " ") {
		if r >= 32 && r < 127 {
			b.WriteRune(r)
		}
	}
	return b.String()
}

func transcribe(audio []byte) (string, error) {
	dir, err := os.MkdirTemp("", "aikon")
	if err != nil {
		return "", err
	}
	defer os.RemoveAll(dir)
	amr := filepath.Join(dir, "in.bin") // AMR or 3GP video; ffmpeg detects the format
	wav := filepath.Join(dir, "in.wav")
	if err := os.WriteFile(amr, audio, 0o600); err != nil {
		return "", err
	}
	ctx, cancel := context.WithTimeout(context.Background(), 90*time.Second)
	defer cancel()
	if out, err := exec.CommandContext(ctx, ffmpegBin, "-y", "-loglevel", "error",
		"-i", amr, "-vn", "-ar", "16000", "-ac", "1", wav).CombinedOutput(); err != nil {
		return "", fmt.Errorf("ffmpeg: %v: %s", err, out)
	}
	out, err := exec.CommandContext(ctx, whisperBin, "-m", whisperMdl, "-f", wav,
		"-l", "auto", "-nt", "-np").Output()
	if err != nil {
		return "", fmt.Errorf("whisper: %v", err)
	}
	return asciiOnly(string(out)), nil
}

func handle(c net.Conn) {
	defer c.Close()
	c.SetDeadline(time.Now().Add(10 * time.Minute)) // phones on 2G upload at only ~2 KB/s
	r := bufio.NewReaderSize(c, 4096)
	line, err := r.ReadString('\n')
	if err != nil {
		return
	}
	line = strings.TrimSpace(line)
	switch {
	case strings.HasPrefix(line, "V "):
		n, err := strconv.Atoi(strings.TrimSpace(line[2:]))
		if err != nil || n <= 0 || n > maxAudio {
			fmt.Fprint(c, "bad size")
			return
		}
		buf := make([]byte, n)
		log.Printf("voice upload starting: %d bytes", n)
		if got, err := io.ReadFull(r, buf); err != nil {
			log.Printf("voice upload incomplete: %d/%d bytes: %v", got, n, err)
			return
		}
		text, err := transcribe(buf)
		if err != nil {
			log.Printf("voice error: %v", err)
			return // empty reply -> phone shows "[voice failed]"
		}
		log.Printf("voice %d bytes -> %q", n, text)
		fmt.Fprint(c, text)
	case strings.HasPrefix(line, "Q "):
		log.Printf("chat message (%d chars), no AI connected", len(line)-2)
		fmt.Fprint(c, "(no AI connected yet)")
	case strings.HasPrefix(line, "GET "):
		body := "pong from AIKON-VXP server " + time.Now().UTC().Format(time.RFC3339) + "\n"
		fmt.Fprintf(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", len(body), body)
	}
}

func main() {
	ln, err := net.Listen("tcp", ":"+env("PORT", "8080"))
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("AIKON-VXP server listening on %s", ln.Addr())
	for {
		c, err := ln.Accept()
		if err != nil {
			continue
		}
		go handle(c)
	}
}
