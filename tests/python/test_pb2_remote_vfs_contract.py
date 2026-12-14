from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def test_remote_vfs_registers_full_file_and_directory_dispatch():
    source = (ROOT / "components/pb2_remote_fs/pb2_remote_fs.c").read_text()
    for operation in (
        "write", "read", "open", "close", "lseek", "fstat", "fsync", "stat",
        "opendir", "readdir", "closedir", "mkdir", "rmdir", "rename", "unlink",
        "ftruncate",
    ):
        assert f".{operation} =" in source
    assert 'esp_vfs_register_fs("/sdcard"' in source
    assert "pb2_uart_bridge_rpc_generation()" in source


def test_remote_profile_branches_before_local_card_diagnostic():
    startup = (ROOT / "main/app_startup.c").read_text()
    assert """#if CONFIG_PB2_REMOTE_STORAGE
#if CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
    ESP_LOGW(TAG, "BENCH: PocketBeagle must be physically removed");
#endif
    app_startup_register_remote_storage();
#else
    app_storage_boot_run_diagnostic();
#endif""" in startup
