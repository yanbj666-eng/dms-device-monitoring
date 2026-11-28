# 本机控制接口(docs/17):与 ui 平级的外部入口,依赖方向 control -> domain,
# 只用领域值对象与请求信号,不依赖 app/ui;QTcpServer 走 Qt Network
add_library(dms_control STATIC
    ControlServer.cpp
)

target_include_directories(dms_control PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_features(dms_control PUBLIC cxx_std_17)
target_link_libraries(dms_control PUBLIC dms_domain dms_common Qt6::Network)
