#pragma once

// 开机预热：联网后先打一次打卡/计划/数学的设备接口，
// 把云端 Serverless 的冷启动耗掉，用户进页面时就不会等好几秒。
class DeviceWarmup {
public:
    static void Start();
};
