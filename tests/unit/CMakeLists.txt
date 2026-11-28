# 单元测试:每个被测模块一个可执行文件,统一注册进 CTest
add_executable(tst_crc32 tst_crc32.cpp)
target_compile_features(tst_crc32 PRIVATE cxx_std_17)
target_link_libraries(tst_crc32 PRIVATE dms_protocol Qt6::Test)
add_test(NAME tst_crc32 COMMAND tst_crc32)

add_executable(tst_framedecoder tst_framedecoder.cpp)
target_compile_features(tst_framedecoder PRIVATE cxx_std_17)
target_link_libraries(tst_framedecoder PRIVATE dms_protocol Qt6::Test)
add_test(NAME tst_framedecoder COMMAND tst_framedecoder)

add_executable(tst_messagecodec tst_messagecodec.cpp)
target_compile_features(tst_messagecodec PRIVATE cxx_std_17)
target_link_libraries(tst_messagecodec PRIVATE dms_protocol Qt6::Test)
add_test(NAME tst_messagecodec COMMAND tst_messagecodec)

add_executable(tst_logging tst_logging.cpp)
target_compile_features(tst_logging PRIVATE cxx_std_17)
target_link_libraries(tst_logging PRIVATE dms_common Qt6::Test)
add_test(NAME tst_logging COMMAND tst_logging)

# QTcpServer 测试对端走 Qt6::Network(经 dms_transport PUBLIC 传递亦可,显式更清晰)
add_executable(tst_tcptransport tst_tcptransport.cpp)
target_compile_features(tst_tcptransport PRIVATE cxx_std_17)
target_link_libraries(tst_tcptransport PRIVATE dms_transport Qt6::Network Qt6::Test)
add_test(NAME tst_tcptransport COMMAND tst_tcptransport)

# UDP 传输:回环真 socket 验 bind/来源隔离/端点共享/写路径(协议 §7)
add_executable(tst_udptransport tst_udptransport.cpp)
target_compile_features(tst_udptransport PRIVATE cxx_std_17)
target_link_libraries(tst_udptransport PRIVATE dms_transport Qt6::Network Qt6::Test)
add_test(NAME tst_udptransport COMMAND tst_udptransport)

# 串口传输:无硬件环境下可复现的错误路径;成功/拔出路径在集成测试补
add_executable(tst_serialtransport tst_serialtransport.cpp)
target_compile_features(tst_serialtransport PRIVATE cxx_std_17)
target_link_libraries(tst_serialtransport PRIVATE dms_transport Qt6::SerialPort Qt6::Test)
add_test(NAME tst_serialtransport COMMAND tst_serialtransport)

add_executable(tst_devicesession tst_devicesession.cpp)
target_compile_features(tst_devicesession PRIVATE cxx_std_17)
target_link_libraries(tst_devicesession PRIVATE dms_domain Qt6::Test)
add_test(NAME tst_devicesession COMMAND tst_devicesession)

# 设备管理器:装配/替换/启停/路由/信号转发(LLD §5)
add_executable(tst_devicemanager tst_devicemanager.cpp)
target_compile_features(tst_devicemanager PRIVATE cxx_std_17)
target_link_libraries(tst_devicemanager PRIVATE dms_domain Qt6::Test)
add_test(NAME tst_devicemanager COMMAND tst_devicemanager)

# 告警引擎:阈值/迟滞/去重/独立确认/陈旧/CRC/失联生命周期(LLD §6)
add_executable(tst_alarmengine tst_alarmengine.cpp)
target_compile_features(tst_alarmengine PRIVATE cxx_std_17)
target_link_libraries(tst_alarmengine PRIVATE dms_domain Qt6::Test)
add_test(NAME tst_alarmengine COMMAND tst_alarmengine)

# 本机控制接口:鉴权/输入校验/受理与终态关联/告警确认/资源上限(docs/17)
add_executable(tst_controlserver tst_controlserver.cpp)
target_compile_features(tst_controlserver PRIVATE cxx_std_17)
target_link_libraries(tst_controlserver PRIVATE dms_control Qt6::Network Qt6::Test)
add_test(NAME tst_controlserver COMMAND tst_controlserver)

# 配置装配层:devices.json + app.ini 全量校验(docs/15)
add_executable(tst_config tst_config.cpp)
target_compile_features(tst_config PRIVATE cxx_std_17)
target_link_libraries(tst_config PRIVATE dms_app Qt6::Test)
add_test(NAME tst_config COMMAND tst_config)

# 持久化基础:SQLite 建库/版本检查/启动恢复/约束(docs/06)
add_executable(tst_database tst_database.cpp)
target_compile_features(tst_database PRIVATE cxx_std_17)
target_link_libraries(tst_database PRIVATE dms_persistence Qt6::Sql Qt6::Test)
add_test(NAME tst_database COMMAND tst_database)

# DB worker:批量双触发/失败重试/队列上限/命令事件/排空(LLD §7)
add_executable(tst_databaseworker tst_databaseworker.cpp)
target_compile_features(tst_databaseworker PRIVATE cxx_std_17)
target_link_libraries(tst_databaseworker PRIVATE dms_persistence Qt6::Sql Qt6::Test)
add_test(NAME tst_databaseworker COMMAND tst_databaseworker)

# 历史查询与 CSV 导出:游标分页/边界快照/转义/原子替换(docs/06 §3,TC-DB-007)
add_executable(tst_repository tst_repository.cpp)
target_compile_features(tst_repository PRIVATE cxx_std_17)
target_link_libraries(tst_repository PRIVATE dms_persistence Qt6::Sql Qt6::Test)
add_test(NAME tst_repository COMMAND tst_repository)

# /utf-8 与警告选项已随 dms_protocol PUBLIC 传播
