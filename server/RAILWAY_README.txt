AIKON-VXP server on Railway (plain TCP, no card)
1. railway.com -> sign in with GitHub.
2. New Project -> Deploy from GitHub repo -> aikon-vxp.
3. Service -> Settings -> Source -> Root Directory = server
4. Service -> Variables -> add PORT = 8080
5. Service -> Settings -> Networking -> TCP Proxy -> internal port 8080
6. Copy the address it shows (name.proxy.rlwy.net:NNNNN). Send it to Claude.
Test in a phone browser: http://that-address/ shows "pong".

(Voice notes need the whisper Dockerfile, which is now "Dockerfile". The chat-only version is Dockerfile.slim.)
Railway free plan has 0.5 GB RAM per service; whisper tiny + ffmpeg should fit, but if the voice step fails, check the logs for memory errors.
