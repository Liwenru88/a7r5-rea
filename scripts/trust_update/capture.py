"""自动转存 cnflasha1：构建转存运行包、执行一次 0336 会话，并把完整镜像持久化到主机。

本模块只负责「把机内一号分区原样取回本机」这一段闭环：
1. 在相机 RAM 盘（/tmp_wbshd）内分块转存 25,100,288 字节，机内两次读取摘要必须一致；
2. 主机逐块下载并立即 fsync，完整镜像摘要必须等于机内整分区摘要；
3. 只有本机镜像已完整落盘并复核后，才允许删除机内 RAM 副本；
4. 任一步失败都保留现场，不自动重试、不发出第二次触发。
"""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import uuid

import builder
from operations import (
    CAPTURE_FORMATS,
    ExistingCaptureOperation,
    KitCaptureOperation,
    LibjitCaptureOperation,
    PARTITION_BYTES,
    ResumableCaptureGoneError,
)
import usb_session

CAPTURE_OPERATIONS = {'libjit': LibjitCaptureOperation, 'kit': KitCaptureOperation}


class CaptureGateError(RuntimeError):
    """转存安全门控失败；携带完整机内报告，供上层写入 result.json 与恢复提示。"""

    def __init__(self, message, report):
        super().__init__(message)
        self.report = report


def progress(message):
    print(f'[trust-update] {message}', flush=True)


def stop_result_ok(report):
    """STOP 返回或内核报 -9（相机先重启 USB）都视为已请求退出服务通道。"""
    return report.get('service_stop_result') == 'returned' or (
        report.get('service_stop_result') == 'stalled'
        and report.get('service_stop_backend_error_code') == -9
    )


def verify_report(report, *, engine, resumed=False):
    """转存会话安全门控：任何一项不满足都不得进入信任写入。"""
    failures = []
    raw_failure = report.get('failure')
    if raw_failure:
        # 已有明确底层异常（如 USBTimeoutError）时只汇报真实异常与明确失败状态，避免未执行到的检查产生连带误报。
        failures.append(f'转存会话失败：{raw_failure}')
        if report.get('preload_unchanged') is False:
            failures.append('/etc/ld.so.preload 未保持或未准确还原')
        if report.get('capture_cleanup_state') == 'failed':
            failures.append(f'机内 RAM 副本清理失败：{report.get("capture_cleanup_error", "未知错误")}')
        return failures

    for key, message in (
        ('protocol_gate_passed', '机内转存协议门控未通过'),
        ('native_capture_complete', '机内转存未完成'),
        ('capture_verified', '本机下载镜像未通过整区摘要校验'),
        ('capture_cleanup_verified', '本次机内 RAM 副本清理未通过校验'),
        ('preload_unchanged', '/etc/ld.so.preload 未保持或未准确还原'),
    ):
        if report.get(key) is not True:
            failures.append(message)
    if report.get('capture_cleanup_state') != 'complete':
        failures.append(f'机内 RAM 副本清理状态为 {report.get("capture_cleanup_state")!r}')
    if report.get('capture_download_chunks') != report.get('capture_expected_chunks'):
        failures.append('本机分块下载数量与编译模板不一致')
    if report.get('partition_writes') != 0:
        failures.append('转存会话出现分区写入记录')
    expected_triggers = 1 if resumed else 2
    expected_writes = 2 if resumed else 4
    if report.get('trigger_attempts') != expected_triggers:
        failures.append(f'转存清理触发次数应为 {expected_triggers}，实际为 {report.get("trigger_attempts")!r}')
    if report.get('fixed_writes_attempted') != expected_writes:
        failures.append(f'转存清理固定写入次数应为 {expected_writes}，实际为 {report.get("fixed_writes_attempted")!r}')
    if report.get('service_stop_attempts') != 1 or not stop_result_ok(report):
        failures.append(
            f'STOP 退出服务通道未按预期完成（attempts={report.get("service_stop_attempts")!r}, '
            f'result={report.get("service_stop_result")!r}）'
        )
    if engine == 'kit' and report.get('debug_commands_sent') is not True:
        failures.append('kit 转存未发出 DEBUG 触发')
    return failures


def _cleanup_materials_ready(package_dir, config):
    mat_dir = Path(package_dir) / 'materials'
    if config.get('engine') == 'libjit':
        return (mat_dir / 'capture-cleanup.so').is_file() and (mat_dir / 'ticket.bin').is_file()
    if config.get('engine') == 'kit':
        return all((mat_dir / f'cleanup-{name}.so').is_file() for name, _ in config.get('preload_baselines', ()))
    return False


def _locate_capture_dirs(target_path):
    """支持传入 trust-update-* 根目录、capture 目录或 capture/session 目录。"""
    target = Path(target_path)
    candidates = (
        (target, target / 'capture/package', target / 'capture/session'),
        (target.parent, target / 'package', target / 'session'),
        (target.parent.parent, target.parent / 'package', target),
    )
    for run_dir, package_dir, session_dir in candidates:
        if (package_dir / 'config.json').is_file() and (session_dir / 'summary.json').is_file():
            return run_dir, package_dir, session_dir
    raise FileNotFoundError(f'目录中未找到可接续的转存运行包与会话记录：{target_path}')


def resolve_resumable_capture(target_path):
    """校验指定运行目录是否满足只读断点接续条件并返回现场描述。"""
    run_dir, package_dir, session_dir = _locate_capture_dirs(target_path)
    if (run_dir / 'cnflasha1.img').exists():
        raise ValueError(f'该目录已完成转存镜像持久化，无需接续：{run_dir / "cnflasha1.img"}')
    config = json.loads((package_dir / 'config.json').read_text())
    summary = json.loads((session_dir / 'summary.json').read_text())
    fmt = config.get('capture_format')
    if fmt not in CAPTURE_FORMATS:
        raise ValueError(f'不支持接续的转存布局：{fmt}')
    if summary.get('native_capture_complete') is not True or not summary.get('native_capture_sha256'):
        raise ValueError('原转存会话尚未在机内完成整分区读取，无法接续')
    if summary.get('capture_cleanup_verified') is True:
        raise ValueError('原转存会话已清理机内 RAM 副本，无法接续')
    if not _cleanup_materials_ready(package_dir, config):
        raise ValueError('原运行包缺少清理载荷文件，无法安全接续并清理机内 RAM 副本')

    chunk_bytes = int(config['capture_chunk_bytes'])
    chunk_count = int(config['capture_chunk_count'])
    partition_bytes = int(config['partition_bytes'])
    expected_cb, expected_cc = CAPTURE_FORMATS[fmt]
    if chunk_bytes != expected_cb or chunk_count != expected_cc or partition_bytes != PARTITION_BYTES:
        raise ValueError('原转存配置分块参数与格式不符')

    reusable = 0
    for index in range(chunk_count):
        chunk_file = session_dir / f'partition-chunk-{index:03d}.bin'
        expected = min(chunk_bytes, partition_bytes - index * chunk_bytes)
        if chunk_file.is_file() and not chunk_file.is_symlink() and chunk_file.stat().st_size == expected:
            reusable += 1

    return {
        'run_dir': str(run_dir),
        'package_dir': str(package_dir),
        'session_dir': str(session_dir),
        'run_id': config['run_id'],
        'engine': config['engine'],
        'capture_format': fmt,
        'chunk_bytes': chunk_bytes,
        'chunk_count': chunk_count,
        'partition_bytes': partition_bytes,
        'reusable_chunks': reusable,
        'total_chunks': chunk_count,
        'native_capture_sha256': summary['native_capture_sha256'],
    }


def find_resumable_capture(local_dir):
    """扫描 .local/ 下最近一次尚未完成且可接续的转存现场；遇更晚已成功运行即停止。"""
    local_dir = Path(local_dir)
    if not local_dir.is_dir():
        return None
    for run_dir in sorted(local_dir.glob('trust-update-*'), key=lambda p: p.name, reverse=True):
        if not run_dir.is_dir():
            continue
        if (run_dir / 'cnflasha1.img').exists():
            # 已有更晚完成的转存镜像，更早的未完成现场已过期，不再提示接续。
            return None
        result_path = run_dir / 'result.json'
        if result_path.is_file():
            try:
                res = json.loads(result_path.read_text())
                if res.get('succeeded') is True and res.get('action') in ('update_trust', 'capture_cnflasha1'):
                    return None
            except (OSError, json.JSONDecodeError, ValueError):
                pass
        try:
            return resolve_resumable_capture(run_dir)
        except (FileNotFoundError, ValueError, KeyError, json.JSONDecodeError, OSError):
            continue
    return None


def resume_capture(
    resumable,
    baseline,
    out_dir,
    *,
    timeout_seconds=300,
    session_fn=usb_session.run_session,
    log_fn=None,
):
    """只读接续原会话：复用已落盘分块，补下剩余分块并在整区校验后清理机内 RAM 副本。"""
    log = log_fn or progress
    out_dir = Path(out_dir)
    out_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    operation = ExistingCaptureOperation(
        resumable['package_dir'],
        resumable['session_dir'],
        baseline_host=baseline,
    )
    session_dir = out_dir / 'session'
    log(
        f'正在接续上次未完成的 cnflasha1 转存 (原会话={resumable["run_id"][:8]}, '
        f'已复用 {resumable["reusable_chunks"]}/{resumable["total_chunks"]} 块)...'
    )
    report = session_fn(session_dir, operation, timeout_seconds=timeout_seconds)
    failure = report.get('failure') or ''
    if failure.startswith('ResumableCaptureGoneError:'):
        exc = ResumableCaptureGoneError(failure)
        exc.report = report
        raise exc
    failures = verify_report(report, engine=resumable['engine'], resumed=True)
    if failures:
        raise CaptureGateError('断点接续转存未通过安全门控：' + '；'.join(failures), report)
    return {
        'run_id': resumable['run_id'],
        'package': resumable['package_dir'],
        'session': str(session_dir),
        'report': report,
        'chunk_count': operation.chunk_count,
        'chunk_bytes': operation.chunk_bytes,
        'partition_bytes': operation.partition_bytes,
        'resumed_from': resumable['run_dir'],
    }


def run_capture(
    engine,
    baseline,
    out_dir,
    *,
    timeout_seconds=300,
    run_id=None,
    builder_mod=builder,
    session_fn=usb_session.run_session,
    fixture_target=None,
    log_fn=None,
):
    """构建转存运行包并执行一次完整会话；返回运行包、证据目录与机内报告。"""
    if engine not in CAPTURE_OPERATIONS:
        raise ValueError(f'不支持的引擎类型：{engine}')
    log = log_fn or progress
    out_dir = Path(out_dir)
    out_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    run_id = run_id or uuid.uuid4().hex
    package = out_dir / 'package'
    log(f'正在编译 cnflasha1 只读转存载荷 (引擎={engine}, 会话={run_id[:8]})...')
    builder_mod.build_capture_package(package, engine, run_id, baseline, fixture_target=fixture_target)
    operation = CAPTURE_OPERATIONS[engine](package)
    session_dir = out_dir / 'session'
    log('正在进入服务通道转存 cnflasha1 并在机内校验后清理本次 RAM 副本（请勿断电或拔插 USB）...')
    report = session_fn(session_dir, operation, timeout_seconds=timeout_seconds)
    failures = verify_report(report, engine=engine)
    if failures:
        raise CaptureGateError('自动转存未通过安全门控：' + '；'.join(failures), report)
    return {
        'run_id': run_id,
        'package': str(package),
        'session': str(session_dir),
        'report': report,
        'chunk_count': operation.chunk_count,
        'chunk_bytes': operation.chunk_bytes,
        'partition_bytes': operation.partition_bytes,
    }


def _write_all(fd, data):
    view = memoryview(data)
    while view:
        written = os.write(fd, view)
        if written <= 0:
            raise OSError('镜像写入失败')
        view = view[written:]


def _fsync_path(path, *, directory=False):
    fd = os.open(path, os.O_RDONLY | (os.O_DIRECTORY if directory else 0) | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
        if hasattr(fcntl, 'F_FULLFSYNC') and not directory:
            fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    finally:
        os.close(fd)


def _write_json(path, payload):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        _write_all(fd, (json.dumps(payload, ensure_ascii=False, indent=2) + '\n').encode('utf-8'))
        os.fsync(fd)
        if hasattr(fcntl, 'F_FULLFSYNC'):
            fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    finally:
        os.close(fd)


def _sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def persist_image(session_dir, image_path, *, report, run_id, chunk_count, chunk_bytes, partition_bytes):
    """把逐块下载结果合并成本机 cnflasha1 镜像，fsync + 读回复核后写回执。

    逐块文件在下载阶段已经各自 fsync，属于持久化证据；本函数只负责合并、复核与回执。
    合并或复核失败时删除本次未完成的镜像文件，避免留下看似可用的半成品。
    """
    session_dir = Path(session_dir)
    image_path = Path(image_path)
    expected_digest = report.get('capture_sha256')
    if not expected_digest:
        raise ValueError('转存报告缺少机内整分区摘要')

    receipt_path = image_path.with_name(image_path.name + '.receipt.json')
    manifest_path = image_path.with_name(image_path.name + '.chunks.json')
    manifest = []
    digest = hashlib.sha256()
    fd = os.open(image_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        for index in range(chunk_count):
            chunk_path = session_dir / f'partition-chunk-{index:03d}.bin'
            chunk = chunk_path.read_bytes()
            expected = min(chunk_bytes, partition_bytes - index * chunk_bytes)
            if len(chunk) != expected:
                raise ValueError(f'本机转存分块 {index} 长度不符：{len(chunk)} != {expected}')
            digest.update(chunk)
            manifest.append({'index': index, 'bytes': len(chunk), 'sha256': hashlib.sha256(chunk).hexdigest()})
            _write_all(fd, chunk)
        os.fsync(fd)
        if hasattr(fcntl, 'F_FULLFSYNC'):
            fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    except BaseException:
        os.close(fd)
        image_path.unlink(missing_ok=True)
        raise
    os.close(fd)

    if image_path.stat().st_size != partition_bytes:
        image_path.unlink(missing_ok=True)
        raise ValueError(f'本机镜像长度不符：{image_path.stat().st_size} != {partition_bytes}')
    if digest.hexdigest() != expected_digest:
        image_path.unlink(missing_ok=True)
        raise ValueError('本机镜像流式摘要与机内整分区摘要不符')
    if _sha256_file(image_path) != expected_digest:
        image_path.unlink(missing_ok=True)
        raise ValueError('本机镜像落盘后重新读取摘要与机内整分区摘要不符')
    _fsync_path(image_path.parent, directory=True)

    receipt = {
        'run_id': run_id,
        'bytes': partition_bytes,
        'sha256': expected_digest,
        'chunks': chunk_count,
        'chunk_bytes': chunk_bytes,
        'file': image_path.name,
        'device': '/dev/cnflasha1',
        'device_number': '252:129',
        'capture_twice_matched': True,
        'preload_unchanged': True,
        'partition_writes': 0,
    }
    _write_json(receipt_path, receipt)
    _write_json(manifest_path, {'run_id': run_id, 'sha256': expected_digest, 'chunks': manifest})
    _fsync_path(receipt_path.parent, directory=True)

    # 镜像、回执与逐块清单均已落盘并复核，本机分块副本只是中间产物。
    for index in range(chunk_count):
        (session_dir / f'partition-chunk-{index:03d}.bin').unlink()
    return receipt
