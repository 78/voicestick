import argparse
import base64
import getpass
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

CERTIFICATE_MAX = 8192
PATCH_MAX = 16384
PE_STREAM_MAX = (1 << 32) - 1 - CERTIFICATE_MAX - 7
OLE_MAGIC = bytes.fromhex('d0cf11e0a1b11ae1')
PIN_MIN, PIN_MAX = 4, 16


def read_pin(from_stdin):
    if from_stdin:
        pin = bytearray(sys.stdin.buffer.readline(PIN_MAX + 3))
        if pin.endswith(b'\n'):
            del pin[-1]
            if pin.endswith(b'\r'):
                del pin[-1]
    else:
        if not sys.stdin.isatty():
            raise ValueError('请在终端输入 PIN，或用 --pin-stdin 从受保护的标准输入读取。')
        try:
            pin = bytearray(getpass.getpass('SafeNet PIN: '), 'ascii')
        except UnicodeError as error:
            raise ValueError('PIN 必须为 4 至 16 个可打印 ASCII 字符。') from error
    if not PIN_MIN <= len(pin) <= PIN_MAX or any(not 0x21 <= byte <= 0x7e for byte in pin):
        pin[:] = bytes(len(pin))
        raise ValueError('PIN 必须为 4 至 16 个可打印 ASCII 字符。')
    return pin


def upload(source, config, timeout, pin, accept):
    header = bytearray(b'X-SafeNet-PIN: ')
    header.extend(pin)
    header.append(10)
    pin[:] = bytes(len(pin))
    try:
        result = subprocess.run(
            ['curl', '--disable', '--config', config, '--globoff', '--proto', '=http,https',
             '--noproxy', '127.0.0.1,localhost', '--no-location',
             '--silent', '--show-error', '--no-verbose', '--fail-with-body',
             '--retry', '0', '--connect-timeout', '10', '--max-time', str(timeout),
             '--max-filesize', str(PATCH_MAX), '--header', f'Accept: {accept}',
             '--header', '@-', '--header', 'Expect:', '--request', 'POST', '--upload-file', source,
             '--output', '-'],
            input=header,
            stdout=subprocess.PIPE,
            check=True,
        )
    finally:
        header[:] = bytes(len(header))
    return result.stdout


def decode_patch(response):
    try:
        return json.loads(response)
    except (UnicodeError, ValueError) as error:
        raise ValueError('签名接口没有返回有效的 JSON 补丁。') from error


def apply_patch(path, patch):
    names = ('version', 'file_size', 'checksum_offset', 'checksum', 'security_directory_offset',
             'certificate_offset', 'certificate_size')
    if not isinstance(patch, dict) or any(type(patch.get(name)) is not int for name in names):
        raise ValueError('签名补丁缺少整数元数据。')
    version, signed_size, checksum_offset, checksum, directory_offset, cert_offset, cert_size = (
        patch[name] for name in names
    )
    file_size = path.stat().st_size
    if (version != 1 or signed_size != file_size or not 0 <= checksum <= 0xffffffff or
            cert_offset != ((file_size + 7) & ~7) or not 8 <= cert_size <= CERTIFICATE_MAX or cert_size % 8):
        raise ValueError('签名补丁的文件大小、校验和或证书表长度无效。')
    try:
        certificate = base64.b64decode(patch.get('certificate_base64'), validate=True)
    except (ValueError, TypeError) as error:
        raise ValueError('签名补丁的 Base64 证书表无效。') from error
    if (len(certificate) != cert_size or
            struct.unpack_from('<IHH', certificate) != (cert_size, 0x0200, 0x0002)):
        raise ValueError('签名补丁没有有效的 WIN_CERTIFICATE。')

    with path.open('r+b') as image:
        dos = image.read(64)
        if len(dos) != 64 or dos[:2] != b'MZ':
            raise ValueError('源文件缺少 DOS 头。')
        pe_offset = struct.unpack_from('<I', dos, 60)[0]
        if not 64 <= pe_offset <= file_size - 26:
            raise ValueError('PE 头超出源文件范围。')
        image.seek(pe_offset)
        header = image.read(26)
        if header[:4] != b'PE\0\0':
            raise ValueError('源文件缺少 PE 头。')
        optional_size = struct.unpack_from('<H', header, 20)[0]
        magic = struct.unpack_from('<H', header, 24)[0]
        data_directory = {0x10b: 96, 0x20b: 112}.get(magic)
        optional_offset = pe_offset + 24
        if (data_directory is None or optional_size < data_directory + 40 or
                checksum_offset != optional_offset + 64 or
                directory_offset != optional_offset + data_directory + 32 or
                directory_offset + 8 > file_size):
            raise ValueError('签名补丁的偏移与源文件 PE 头不匹配。')
        image.seek(directory_offset)
        if image.read(8) != bytes(8):
            raise ValueError('源文件已经有证书表。')

        image.seek(checksum_offset)
        image.write(struct.pack('<I', checksum))
        image.seek(directory_offset)
        image.write(struct.pack('<II', cert_offset, cert_size))
        image.seek(file_size)
        image.write(bytes(cert_offset - file_size))
        image.write(certificate)


def msi_options(snapshot):
    try:
        import olefile
    except ImportError as error:
        raise ValueError('MSI 签名需要 olefile，请运行 python3 -m pip install olefile。') from error
    with olefile.OleFileIO(snapshot) as storage:
        if storage.root.clsid != '000C1084-0000-0000-C000-000000000046':
            raise ValueError('输入文件缺少 Windows Installer 安装数据库标识。')
        if storage.exists('\x05DigitalSignature') or storage.exists('\x05MsiDigitalSignatureEx'):
            raise ValueError('MSI 已有签名流，请提供未签名的安装包。')
    return ['-add-msi-dse']


def sign_container(snapshot, magic, config, timeout, pin_from_stdin, cafile):
    try:
        from asn1crypto import cms
        from authenticode_content import MICROSOFT_CTL, SPC_INDIRECT_DATA, read_unsigned_content
    except ImportError as error:
        raise ValueError('此格式需要 asn1crypto，请运行 python3 -m pip install asn1crypto。') from error
    tool = shutil.which('osslsigncode')
    if not tool:
        raise ValueError('请安装支持 extract-data 的 osslsigncode（已测试 2.10），并将其加入 PATH。')
    work = snapshot.parent
    catalog = snapshot.suffix.lower() == '.cat'
    options = ['-h', 'sha256']
    if catalog:
        # A Windows catalog already is a PKCS#7 SignedData containing a CTL.
        envelope_path = snapshot
    else:
        if magic == OLE_MAGIC or snapshot.suffix.lower() == '.msi':
            options.extend(msi_options(snapshot))
        else:
            existing = subprocess.run([tool, 'extract-signature', '-in', snapshot,
                                       '-out', work / 'existing.der'], capture_output=True)
            if existing.returncode == 0:
                raise ValueError('输入文件已有签名，请提供未签名的文件。')
        envelope_path = work / 'indirect.der'
        subprocess.run([tool, 'extract-data', *options, '-in', snapshot, '-out', envelope_path], check=True)

    oid = MICROSOFT_CTL if catalog else SPC_INDIRECT_DATA
    envelope, attributes = read_unsigned_content(envelope_path, oid)
    request = work / 'attributes.der'
    request.write_bytes(attributes.dump())
    response = upload(request, config, timeout, read_pin(pin_from_stdin), 'application/pkcs7-signature')
    signed = cms.ContentInfo.load(response, strict=True)
    if signed['content_type'].native != 'signed_data':
        raise ValueError('板端没有返回 PKCS#7 签名。')
    data = signed['content']
    if (data['encap_content_info']['content_type'].dotted != oid or len(data['signer_infos']) != 1 or
            data['signer_infos'][0]['signed_attrs'].untag().dump() != attributes.dump()):
        raise ValueError('板端签名与本次请求不匹配。')
    data['encap_content_info'] = envelope['content']['encap_content_info']
    signature = work / 'signature.der'
    signature.write_bytes(signed.dump())
    trust = ['-CAfile', cafile] if cafile else []
    if catalog:
        subprocess.run([tool, 'verify', *trust, '-in', signature], check=True)
        return signature
    result = work / ('signed' + snapshot.suffix)
    # attach-signature also verifies the assembled file before it is published.
    subprocess.run([tool, 'attach-signature', *options, *trust, '-sigin', signature,
                    '-in', snapshot, '-out', result], check=True)
    return result


def sign(source, output, config, timeout, pin_from_stdin, cafile=None):
    if not source.is_file() or not 0 < source.stat().st_size <= PE_STREAM_MAX:
        raise ValueError('请输入大小有效的待签名文件。')
    if output.exists() or output.is_symlink():
        raise FileExistsError(f'输出文件已存在：{output}')
    if timeout <= 0:
        raise ValueError('超时必须大于零。')

    # Hash and sign one snapshot even if the caller replaces the original file.
    with TemporaryDirectory(prefix='.esp32-sign-', dir=output.parent) as directory:
        work = Path(directory)
        snapshot = work / ('source' + source.suffix)
        shutil.copyfile(source, snapshot)
        with snapshot.open('rb') as image:
            magic = image.read(8)
        if magic.startswith(b'MZ') and source.suffix.lower() not in ('.msi', '.cat'):
            response = upload(snapshot, config, timeout, read_pin(pin_from_stdin), 'application/json')
            apply_patch(snapshot, decode_patch(response))
            signed = snapshot
            summary = f'{output}（签名 JSON {len(response)} 字节）'
        else:
            signed = sign_container(snapshot, magic, config, timeout, pin_from_stdin, cafile)
            summary = str(output)
        os.link(signed, output)
    print(summary)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='使用 ESP32 为 Windows 文件生成 Authenticode 签名')
    parser.add_argument('input', type=Path)
    parser.add_argument('-o', '--output', type=Path)
    parser.add_argument('--config', type=Path, required=True, help='串口设置工具生成的 signer.curl')
    parser.add_argument('--cafile', type=Path, help='本地 osslsigncode 验签用的可信 CA 证书 PEM 文件')
    parser.add_argument('--pin-stdin', action='store_true', help='从标准输入读取一行 SafeNet PIN')
    parser.add_argument('--timeout', type=int, default=900, help='HTTP 上传和签名超时秒数')
    args = parser.parse_args()
    output = args.output or args.input.with_name(f'{args.input.stem}-signed{args.input.suffix}')
    try:
        sign(args.input, output, args.config, args.timeout, args.pin_stdin, args.cafile)
    except subprocess.CalledProcessError as error:
        response = (error.stdout or b'').strip()
        if response in (
            b'A supported SafeNet signing token is required',
            b'Out of memory',
            b'SafeNet signing could not be completed',
            b'SafeNet rejected the PIN or the PIN is blocked',
        ):
            print(f'Signing service: {response.decode("ascii")}', file=sys.stderr)
        sys.exit(f'{Path(error.cmd[0]).name} 失败（退出码 {error.returncode}）。')
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    except (EOFError, KeyboardInterrupt):
        sys.exit('已取消。')
