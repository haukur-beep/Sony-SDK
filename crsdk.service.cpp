#include <chrono>
#include <cstring>
#include <ctime>
#if defined(USE_EXPERIMENTAL_FS)
#include <experimental/filesystem>
namespace fs = std::experimental::filesystem;
#else
#include <filesystem>
namespace fs = std::filesystem;
#endif
#include <iostream>
#include <vector>
#include <string>
#include <map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <algorithm>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <sstream>

// SDK Headers - Order is critical due to SDK header dependency issues
#include "CrTypes.h"
#include "CrDefines.h"
#include "CrError.h"
#include "ICrCameraObjectInfo.h"
#include "IDeviceCallback.h"
#include "CrDeviceProperty.h"
#include "CameraRemote_SDK.h"

namespace SDK = SCRSDK;

// Global constants
const int PORT = 8888;
const std::string SAVE_DIR = "/home/pi/captures/";

// Global state
std::atomic<bool> g_running{true};

// Forward decls
std::string json_escape(const std::string& s);

// ----------------------------------------------------------------------------
// Camera Controller
// ----------------------------------------------------------------------------
class CameraController : public SDK::IDeviceCallback {
public:
    SDK::ICrCameraObjectInfo* info = nullptr;
    SDK::CrDeviceHandle handle = 0;
    bool connected = false;
    std::string serial;  // 12-char USB serial from GetId()
    std::string model;
    std::string save_path;  // Per-camera folder: /home/pi/captures/<serial>/
    std::mutex cam_mtx;
    
    // Transfer state tracking
    std::atomic<bool> transfer_complete{false};
    std::atomic<bool> transfer_success{false};
    std::atomic<bool> contents_list_ready{false};
    std::atomic<CrInt32u> transfer_notify{0};
    std::atomic<CrInt32u> transfer_progress{0};
    std::condition_variable transfer_cv;

    std::atomic<bool> is_connected_cb{false};

    CameraController(SDK::ICrCameraObjectInfo* i) : info(i) {
        if (info) {
            serial = (const char*)info->GetId();
            model = (const char*)info->GetModel();
            save_path = SAVE_DIR + serial + "/";
        }
    }

    ~CameraController() {
        disconnect();
        if (info) {
            info->Release();
            info = nullptr;
        }
    }

    void disconnect() {
        std::lock_guard<std::mutex> lock(cam_mtx);
        if (handle && connected) {
            SDK::Disconnect(handle);
            SDK::ReleaseDevice(handle);
        }
        handle = 0;
        connected = false;
        is_connected_cb = false;
    }

    // IDeviceCallback overrides - must match IDeviceCallback.h signatures exactly
    void OnConnected(SDK::DeviceConnectionVersioin) override {
        std::cout << "[Cam " << serial << "] Connected callback\n";
        is_connected_cb = true;
        transfer_cv.notify_all();
    }
    
    void OnDisconnected(CrInt32u error) override {
        std::cout << "[Cam " << serial << "] Disconnected callback (Error: " << std::hex << error << ")\n";
        connected = false;  // Mark as disconnected
        is_connected_cb = false;
    }

    void OnCompleteDownload(CrChar* filename, CrInt32u type = 0xFFFFFFFF) override {
        std::cout << "[Cam " << serial << "] Download Complete: " << (filename ? (const char*)filename : "null") << "\n";
    }

    void OnNotifyContentsTransfer(CrInt32u notify, SDK::CrContentHandle handle, CrChar* filename = 0) override {
        // Optional
    }

    void OnWarning(CrInt32u warning) override {
        std::cout << "[Cam " << serial << "] Warning: " << std::hex << warning << "\n";
    }

    void OnError(CrInt32u error) override {
        std::cout << "[Cam " << serial << "] Error: " << std::hex << error << "\n";
    }
    
    // Stub other virtuals to be safe
    void OnPropertyChanged() override {}
    void OnLvPropertyChanged() override {}
    void OnPropertyChangedCodes(CrInt32u, CrInt32u*) override {}
    void OnLvPropertyChangedCodes(CrInt32u, CrInt32u*) override {}
    void OnNotifyRemoteTransferResult(CrInt32u notify, CrInt32u per, CrChar* filename) override {
        std::lock_guard<std::mutex> lock(cam_mtx);
        transfer_notify = notify;
        transfer_progress = per;
        
        // 0x20093 = OK, 0x20094 = NG, 0x20095 = DeviceBusy, 0x20099 = InProgress
        if (notify == 0x20093) {
            std::cout << "[Cam " << serial << "] Transfer complete!\n";
            transfer_complete = true;
            transfer_success = true;
            transfer_cv.notify_all();
        } else if (notify == 0x20094 || notify == 0x20095) {
            std::cout << "[Cam " << serial << "] Transfer failed: 0x" << std::hex << notify << std::dec << "\n";
            transfer_complete = true;
            transfer_success = false;
            transfer_cv.notify_all();
        } else if (notify == 0x20099) {
            std::cout << "[Cam " << serial << "] Transfer progress: " << per << "%\n";
            transfer_cv.notify_all();
        }
    }
    void OnNotifyRemoteTransferResult(CrInt32u notify, CrInt32u per, CrInt8u* data, CrInt64u size) override {
        std::cout << "[Cam " << serial << "] RemoteTransfer (data) notify=" << std::hex << notify << std::dec 
                  << " progress=" << per << "% size=" << size << "\n";
    }
    void OnNotifyRemoteTransferContentsListChanged(CrInt32u notify, CrInt32u slot, CrInt32u addSize) override {
        // Keep this light to ensure callback can run
        contents_list_ready = true;
        transfer_cv.notify_all();
        std::cout << "[Cam " << serial << "] ContentsListChanged notify=0x" << std::hex << notify << std::dec 
                  << " slot=" << slot << " addSize=" << addSize << "\n";
    }

    bool connect() {
        {
            std::lock_guard<std::mutex> lk(cam_mtx);
            if (connected) return true;
            contents_list_ready = false;  // Reset before connect
        }
        
        handle = 0;
        // Connect in Remote mode for camera control and settings
        // Try without reconnect flag to ensure events flow in service
        auto err = SDK::Connect(info, this, &handle, SDK::CrSdkControlMode_Remote, SDK::CrReconnecting_OFF);
        
        if (CR_FAILED(err)) {
            std::cerr << "[Cam " << serial << "] Connect failed: " << std::hex << err << "\n";
            return false;
        }
        
        std::cout << "[Cam " << serial << "] Connected in Remote mode\n";
        
        // Brief settle time without holding lock so callbacks can fire
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        
        // Now wait for memory card indexing callback
        std::unique_lock<std::mutex> lk(cam_mtx);
        std::cout << "[Cam " << serial << "] Waiting for memory card indexing...\n";
        bool indexed = transfer_cv.wait_for(lk, std::chrono::seconds(15), 
                                            [this]{ return contents_list_ready.load(); });
        
        if (indexed) {
            std::cout << "[Cam " << serial << "] Memory card indexed successfully\n";
        } else {
            std::cout << "[Cam " << serial << "] WARNING: Memory card indexing timeout, downloads may fail\n";
        }
        
        connected = true;
        
        // Create per-camera folder for downloaded images
        try { fs::create_directories(save_path); } catch(...) {}
        
        std::cout << "[Cam " << serial << "] NOTE: Camera will save to memory card, trigger via Pico multiport\n";
        
        return true;
    }
    
    bool switch_to_contents_transfer_mode() {
        // NOTE: Caller must hold cam_mtx lock
        if (!connected) return false;
        
        std::cout << "[Cam " << serial << "] Switching to ContentsTransfer mode...\n";
        
        // Disconnect from Remote mode
        SDK::Disconnect(handle);
        connected = false;
        handle = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        
        // Reconnect in ContentsTransfer mode
        auto err = SDK::Connect(info, this, &handle, SDK::CrSdkControlMode_ContentsTransfer, SDK::CrReconnecting_ON);
        
        if (CR_FAILED(err)) {
            std::cerr << "[Cam " << serial << "] Reconnect in ContentsTransfer failed: 0x" << std::hex << err << std::dec << "\n";
            // Try to reconnect in Remote mode as fallback
            handle = 0;
            SDK::Connect(info, this, &handle, SDK::CrSdkControlMode_Remote, SDK::CrReconnecting_ON);
            return false;
        }
        
        // Wait for connection
        for (int i=0; i<30; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        
        connected = true;
        std::cout << "[Cam " << serial << "] Now in ContentsTransfer mode\n";
        
        return true;
    }
    
    bool switch_back_to_remote_mode() {
        // NOTE: Caller must hold cam_mtx lock
        if (!connected) return false;
        
        std::cout << "[Cam " << serial << "] Switching back to Remote mode...\n";
        
        // Disconnect from ContentsTransfer
        SDK::Disconnect(handle);
        connected = false;
        handle = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        
        // Reconnect in Remote mode
        auto err = SDK::Connect(info, this, &handle, SDK::CrSdkControlMode_Remote, SDK::CrReconnecting_ON);
        
        if (CR_FAILED(err)) {
            std::cerr << "[Cam " << serial << "] Reconnect in Remote failed: 0x" << std::hex << err << std::dec << "\n";
            return false;
        }
        
        for (int i=0; i<30; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        
        connected = true;
        std::cout << "[Cam " << serial << "] Back in Remote mode\n";
        
        return true;
    }

    bool download_latest() {
        // Download latest image using RemoteTransfer mode (no mode switching needed!)
        std::unique_lock<std::mutex> lock(cam_mtx);
        
        if (!connected) {
            std::cerr << "[Cam " << serial << "] Download failed: not connected\n";
            return false;
        }
        
        std::cout << "[Cam " << serial << "] Starting download from memory card...\n";
        
        // Reset transfer state (but NOT contents_list_ready - that stays set from connection!)
        transfer_complete = false;
        transfer_success = false;
        
        // Step 1: Set save path
        auto err = SDK::SetSaveInfo(handle, (CrChar*)save_path.c_str(), (CrChar*)"DSC", -1);
        if (CR_FAILED(err)) {
            std::cerr << "[Cam " << serial << "] SetSaveInfo failed: 0x" << std::hex << err << std::dec << "\n";
            return false;
        }
        
        // Step 2: Get contents info list for both slots (callback may not fire in service, just try directly)
        SDK::CrContentsInfo* contents_list = nullptr;
        CrInt32u ncontents = 0;
        SDK::CrSlotNumber active_slot = SDK::CrSlotNumber_Slot1;
        SDK::CrCaptureDate dummy_date{}; // pass non-null per SDK signature
        
        // Try Slot 1 first
        err = SDK::GetRemoteTransferContentsInfoList(
            handle, 
            SDK::CrSlotNumber_Slot1,
            SDK::CrGetContentsInfoListType_All,
            &dummy_date,  // captureDate
            1000,     // maxNums
            &contents_list, 
            &ncontents
        );
        if (CR_SUCCEEDED(err) && contents_list && ncontents > 0) {
            active_slot = SDK::CrSlotNumber_Slot1;
        } else {
            // Try Slot 2
            if (contents_list) SDK::ReleaseRemoteTransferContentsInfoList(handle, contents_list);
            err = SDK::GetRemoteTransferContentsInfoList(
                handle, 
                SDK::CrSlotNumber_Slot2,
                SDK::CrGetContentsInfoListType_All,
                &dummy_date,  // captureDate
                1000,     // maxNums
                &contents_list, 
                &ncontents
            );
            if (CR_SUCCEEDED(err) && contents_list && ncontents > 0) {
                active_slot = SDK::CrSlotNumber_Slot2;
            } else {
                std::cerr << "[Cam " << serial << "] No contents found on any slot\n";
                if (contents_list) SDK::ReleaseRemoteTransferContentsInfoList(handle, contents_list);
                return false;
            }
        }
        
        std::cout << "[Cam " << serial << "] Found " << ncontents << " files on slot " 
                  << (active_slot == SDK::CrSlotNumber_Slot1 ? 1 : 2) << "\n";
        
        // Get latest content
        SDK::CrContentsInfo* latest_content = &contents_list[ncontents - 1];
        if (latest_content->filesNum == 0) {
            std::cerr << "[Cam " << serial << "] Latest content has no files\n";
            SDK::ReleaseRemoteTransferContentsInfoList(handle, contents_list);
            return false;
        }
        
        SDK::CrContentsFile* file = &latest_content->files[0];
        
        std::cout << "[Cam " << serial << "] Downloading latest file (size: " << file->fileSize << " bytes)\n";
        
        // Step 4: Cancel any stuck transfers
        SDK::ControlGetRemoteTransferContentsDataFile(handle, SDK::CrGetContentsDataControlType_Cancel);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        
        // Step 5: Initiate download with 4MB division size (CRITICAL!)
        CrInt32u divisionSize = 0x400000; // 4MB chunks
        
        auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::string filename = "img_" + std::to_string(ts) + ".ARW";
        
        err = SDK::GetRemoteTransferContentsDataFile(
            handle,
            active_slot,
            latest_content->contentId,
            file->fileId,
            divisionSize,
            (CrChar*)save_path.c_str(),
            (CrChar*)filename.c_str()
        );
        
        SDK::ReleaseRemoteTransferContentsInfoList(handle, contents_list);
        
        if (CR_FAILED(err)) {
            std::cerr << "[Cam " << serial << "] GetRemoteTransferContentsDataFile failed: 0x" << std::hex << err << std::dec << "\n";
            return false;
        }
        
        std::cout << "[Cam " << serial << "] Download initiated, waiting for completion...\n";
        
        // Step 6: Wait for transfer to complete (up to 60 seconds)
        transfer_complete = false;
        bool completed = transfer_cv.wait_for(lock, std::chrono::seconds(60), 
                                              [this]{ return transfer_complete.load(); });
        
        if (!completed) {
            std::cerr << "[Cam " << serial << "] Download timeout (60 seconds)\n";
            return false;
        }
        
        if (!transfer_success) {
            std::cerr << "[Cam " << serial << "] Download failed with notify=0x" << std::hex << transfer_notify.load() << std::dec << "\n";
            return false;
        }
        
        std::cout << "[Cam " << serial << "] Download complete!\n";
        return true;
    }
    
    std::string get_status_json() {
        std::stringstream ss;
        ss << "{\"serial\":\"" << json_escape(serial) << "\", \"model\":\"" << json_escape(model) << "\", \"connected\":" << (connected?"true":"false") << ", \"save_path\":\"" << json_escape(save_path) << "\"}";
        return ss.str();
    }
};

// ----------------------------------------------------------------------------
// Service Manager
// ----------------------------------------------------------------------------
class ServiceManager {
    std::map<std::string, std::shared_ptr<CameraController>> cameras;
    std::mutex mgr_mtx;
    std::atomic<bool> pause_enumeration{false};

public:
    void update_cameras() {
        if (pause_enumeration) return;  // Don't enumerate while cameras are initializing
        SDK::ICrEnumCameraObjectInfo* enum_list = nullptr;
        auto err = SDK::EnumCameraObjects(&enum_list, 3);
        if (CR_FAILED(err) || !enum_list) return;

        auto count = enum_list->GetCount();
        std::lock_guard<std::mutex> lock(mgr_mtx);
        
        for (CrInt32u i = 0; i < count; ++i) {
            auto info = enum_list->GetCameraObjectInfo(i);
            if (!info) continue;
            std::string serial_id = (const char*)info->GetId();

            if (cameras.find(serial_id) == cameras.end()) {
                std::cout << "[Service] Found new camera: " << serial_id << "\n";
                
                // TEMPORARY: Only connect first camera to test connection limit theory
                if (cameras.size() >= 1) {
                    std::cout << "[Service] Skipping camera (testing with 1 camera only)\n";
                    continue;
                }
                
                // Clone camera info to ensure lifetime beyond enumerator
                auto name   = (CrChar*)info->GetName();
                auto model  = (CrChar*)info->GetModel();
                CrInt16 pid = info->GetUsbPid();
                CrInt32u idType = info->GetIdType();
                CrInt32u idSize = info->GetIdSize();
                auto id    = (CrInt8u*)info->GetId();
                auto conn  = (CrChar*)info->GetConnectionTypeName();
                auto adap  = (CrChar*)info->GetAdaptorName();
                auto pair  = (CrChar*)info->GetPairingNecessity();
                CrInt32u ssh = info->GetSSHsupport();
                
                SDK::ICrCameraObjectInfo* info_clone = SDK::CreateCameraObjectInfo(
                    name, model, pid, idType, idSize, id, conn, adap, pair, ssh);
                if (!info_clone) {
                    std::cerr << "[Service] Failed to clone camera info for " << serial_id << "\n";
                    continue;
                }
                
                auto cam = std::make_shared<CameraController>(info_clone);
                cameras[serial_id] = cam;
                pause_enumeration = true;  // Pause enumeration during/after connection (diagnostic)
                cam->connect();
                // Intentionally leave pause_enumeration = true to avoid re-enumeration interference
            }
        }
        
        if (enum_list) enum_list->Release();
    }

    std::string handle_command(const std::string& cmd_str) {
        std::string response = "{\"ok\": false, \"error\": \"unknown command\"}";

        if (cmd_str.find("\"action\":\"status\"") != std::string::npos || cmd_str.find("\"action\": \"status\"") != std::string::npos) {
            std::stringstream ss;
            ss << "{\"ok\": true, \"cameras\": [";
            std::lock_guard<std::mutex> lock(mgr_mtx);
            bool first = true;
            for (auto& kv : cameras) {
                if (!first) ss << ",";
                ss << kv.second->get_status_json();
                first = false;
            }
            ss << "]}";
            response = ss.str();
        }
        else if (cmd_str.find("\"action\":\"download\"") != std::string::npos || cmd_str.find("\"action\": \"download\"") != std::string::npos) {
             std::lock_guard<std::mutex> lock(mgr_mtx);
             int downloaded = 0;
             for (auto& kv : cameras) {
                 if (kv.second->download_latest()) downloaded++;
             }
             response = "{\"ok\": true, \"downloaded\": " + std::to_string(downloaded) + "}";
        }
        else if (cmd_str.find("\"action\":\"reconnect\"") != std::string::npos) {
             std::lock_guard<std::mutex> lock(mgr_mtx);
             for (auto& kv : cameras) {
                 std::cout << "[Service] Reconnecting camera: " << kv.first << "\n";
                 kv.second->disconnect();
                 std::this_thread::sleep_for(std::chrono::milliseconds(500));
                 kv.second->connect();  // SetSaveInfo is always re-applied in connect()
             }
             response = "{\"ok\": true}";
        }
        
        return response;
    }
};

ServiceManager g_mgr;

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------
std::string json_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

// ----------------------------------------------------------------------------
// TCP Server
// ----------------------------------------------------------------------------
void tcp_server_thread() {
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == 0) {
        perror("socket failed");
        return;
    }
    
    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt));
    
    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(PORT);
    
    if (bind(server_fd, (struct sockaddr*)&address, sizeof(address)) < 0) {
        perror("bind failed");
        return;
    }
    
    if (listen(server_fd, 3) < 0) {
        perror("listen failed");
        return;
    }
    
    std::cout << "[Server] Listening on port " << PORT << "\n";
    
    while (g_running) {
        int new_socket = accept(server_fd, nullptr, nullptr);
        if (new_socket < 0) continue;
        
        char buffer[1024] = {0};
        int valread = read(new_socket, buffer, 1024);
        if (valread > 0) {
            std::string cmd(buffer, valread);
            std::cout << "[Server] Received: " << cmd << "\n";
            std::string resp = g_mgr.handle_command(cmd);
            send(new_socket, resp.c_str(), resp.length(), 0);
        }
        close(new_socket);
    }
}

// ----------------------------------------------------------------------------
// Main
// ----------------------------------------------------------------------------
int main() {
    SDK::Init();
    std::cout << "[Main] SDK Initialized.\n";

    // Start TCP thread
    std::thread t_server(tcp_server_thread);
    t_server.detach();

    // Main loop
    while (g_running) {
        g_mgr.update_cameras();
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }

    SDK::Release();
    return 0;
}
