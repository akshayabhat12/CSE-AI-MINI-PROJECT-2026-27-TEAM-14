# StreamX – Adaptive Video Streaming System

**Team:** 14  
**Theme:** 03

## 1. About the Project

StreamX is an adaptive video streaming system developed using C++.

It provides smooth video playback by automatically adjusting video quality according to changing network conditions.

The system also supports multiple clients, video caching, server-side request management, and performance monitoring.

## 2. Problem Statement

Video streaming over a network can experience buffering, delays, and interruptions due to changes in internet speed and network conditions.

The objective of StreamX is to develop a streaming system that:

- Automatically adjusts video quality based on network conditions.
- Reduces buffering and improves playback.
- Supports multiple users connecting simultaneously.
- Manages video requests efficiently.
- Uses caching to improve content delivery.
- Monitors server performance and resource usage.

## 3. Key Features

- **Adaptive Bitrate Streaming:** Automatically adjusts video quality based on network conditions.
- **Multiple Client Connections:** Allows multiple devices to connect to the same streaming server.
- **Video Playback:** Provides a browser-based video streaming interface.
- **Caching:** Stores frequently accessed video data to improve delivery.
- **Client Management:** Handles multiple user requests.
- **Admin Dashboard:** Provides information about server activity and performance.
- **Performance Testing:** Supports simulated clients for testing server performance.

## 4. Multiple Device Connections

StreamX supports multiple clients connecting to a single streaming server.

Clients can connect using different devices, such as:

- Laptops
- Desktop computers
- Mobile phones
- Tablets

Devices connected to the same Wi-Fi or local network can access the streaming application through the server laptop's IP address.

### How to Connect Multiple Devices

**Step 1: Start the StreamX server** on the host laptop.

```bash
./run.sh
```

**Step 2: Find the host laptop's IP address.**

```bash
hostname -I
```

Example:

```text
192.168.1.10
```

**Step 3:** Connect other laptops or mobile phones to the same Wi-Fi network.

**Step 4:** Open a browser on another device and enter:

```text
http://192.168.1.10:8080
```

Replace the example IP address with the actual IP address of the host laptop.

**Note:** The server must listen on a network-accessible interface, and the firewall must allow port 8080. WSL networking may also require additional configuration.

## 5. Technology Stack

| Technology | Purpose |
|---|---|
| C++ | Backend server and core functionality |
| HTML | Web page structure |
| CSS | Website styling |
| JavaScript | Frontend functionality and video player |
| SQLite | Database management |
| FFmpeg | Video processing and HLS generation |
| CMake | Project building |
| Docker | Containerization |
| Kubernetes | Container deployment and management |
| Python | Supporting scripts and tools |

## 6. Requirements

Before running the project, install:

- Ubuntu or WSL
- G++ compiler
- CMake
- FFmpeg
- SQLite development library
- Python 3

## 7. Commands to Run the Project

### Step 1: Install Dependencies

```bash
sudo apt update

sudo apt install -y build-essential cmake ffmpeg libsqlite3-dev python3
```

### Step 2: Navigate to the Project Directory

```bash
cd StreamX
```

### Step 3: Give Execution Permission

```bash
chmod +x run.sh
```

### Step 4: Start the Project

```bash
./run.sh
```

The script automatically builds the project if required and starts the streaming server.

### Step 5: Open the Application

Open your browser and visit:

**http://localhost:8080**

Available pages:

| Page | URL |
|---|---|
| Home Page | http://localhost:8080 |
| Admin Dashboard | http://localhost:8080/admin.html |
| Client Dashboard | http://localhost:8080/client.html |

## 8. Testing

To execute the project test cases:

```bash
./run.sh test
```

## 9. Run Performance Demo

To start the demo with simulated clients:

```bash
./run.sh demo
```

This helps test how the server handles multiple simulated users.

## 10. Project Structure

```text
StreamX/
│
├── abr/                 # Adaptive bitrate algorithms
├── common/              # Common utility functions
├── deploy/              # Deployment configuration
│   └── k8s/              # Kubernetes files
├── docs/                # Project documentation
├── media/               # Video information and posters
├── server/              # C++ streaming server
├── tests/               # Test cases
├── third_party/         # External libraries
├── tools/               # Helper scripts and tools
├── traces/              # Network trace files
├── web/                 # Frontend files
│
├── CMakeLists.txt       # Build configuration
├── Dockerfile           # Docker configuration
├── docker-compose.yml   # Docker Compose configuration
├── run.sh               # Project execution script
└── README.md            # Project documentation
```

## 11. Expected Outcome

StreamX provides a browser-based adaptive video streaming platform that:

- Delivers video based on changing network conditions.
- Supports multiple devices connecting to one server.
- Reduces buffering through adaptive streaming and caching.
- Handles multiple client requests.
- Provides dashboards for monitoring streaming activity and server performance.

---

**Project Name:** StreamX – Adaptive Video Streaming System  
**Team Number:** 14  
**Theme Number:** 03
