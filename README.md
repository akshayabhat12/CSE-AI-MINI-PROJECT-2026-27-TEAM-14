# StreamX – Adaptive Video Streaming System

## 1. About the Project

StreamX is an adaptive video streaming system designed to provide smooth video playback even when internet speed changes.

When network speed becomes slow or fast, the system adjusts the video quality automatically to reduce buffering and improve the viewing experience.

It also manages multiple users, video requests, caching, and server performance.

## 2. Problem Statement

Watching videos over a network can sometimes cause buffering, delays, and interruptions because internet speed is not always stable.

The goal of this project is to develop a video streaming system that:
- Automatically adjusts video quality based on network conditions.
- Reduces buffering and improves playback.
- Handles multiple users at the same time.
- Manages video requests and caching efficiently.
- Monitors server and streaming performance.

## 3. Technology Stack

| Technology | Purpose |
|---|---|
| C++ | Backend server and core logic |
| HTML | Web page structure |
| CSS | Website styling |
| JavaScript | Frontend functionality and video player |
| SQLite | Database management |
| FFmpeg | Video processing and HLS generation |
| CMake | Building the C++ project |
| Docker | Containerization |
| Kubernetes | Deployment and management of containers |

## 4. Requirements

- Ubuntu / WSL
- C++ compiler (G++)
- CMake
- FFmpeg
- SQLite development library
- Python 3

## 5. Commands to Run the Project

### Step 1: Install dependencies

```bash
sudo apt update

sudo apt install -y build-essential cmake ffmpeg libsqlite3-dev python3
```

### Step 2: Navigate to the project folder

```bash
cd StreamX
```

### Step 3: Run the project

```bash
chmod +x run.sh
./run.sh
```

The script builds the project if required and starts the streaming server.

### Step 4: Open the application

Open your browser and visit:

**http://localhost:8080**

Available pages:

- Home Page: `http://localhost:8080`
- Admin Dashboard: `http://localhost:8080/admin.html`
- Client Dashboard: `http://localhost:8080/client.html`

## 6. Run Tests

To execute the project tests:

```bash
./run.sh test
```

## 7. Run Demo

To start the demo with simulated clients:

```bash
./run.sh demo
```

## 8. Project Structure

```text
StreamX/
│
├── abr/              # Adaptive bitrate algorithms
├── common/           # Common utility functions
├── deploy/           # Kubernetes deployment files
├── docs/             # Project documentation
├── media/            # Video information and posters
├── server/           # C++ streaming server
├── tests/            # Test cases
├── third_party/      # External libraries
├── tools/            # Helper scripts and tools
├── traces/           # Network trace files
├── web/              # Frontend files
│
├── CMakeLists.txt    # Build configuration
├── Dockerfile        # Docker configuration
├── docker-compose.yml
└── run.sh            # Project execution script
```

## 9. Expected Outcome

StreamX provides an adaptive video streaming platform that automatically responds to changing network conditions, supports multiple clients, and helps improve video playback performance.

---

**Project:** StreamX – Adaptive Video Streaming System  
**Team:** 14  
**Theme:** 03
