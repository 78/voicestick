from hashlib import sha256

from asn1crypto import algos, cms, core


SPC_INDIRECT_DATA = '1.3.6.1.4.1.311.2.1.4'
MICROSOFT_CTL = '1.3.6.1.4.1.311.10.1'


def read_unsigned_content(path, expected_oid):
    envelope = cms.ContentInfo.load(path.read_bytes(), strict=True)
    if envelope['content_type'].native != 'signed_data' or len(envelope['content']['signer_infos']):
        raise ValueError('输入必须是未签名的 Authenticode 对象。')
    content = envelope['content']['encap_content_info']
    if content['content_type'].dotted != expected_oid or not isinstance(content['content'], core.Any):
        raise ValueError('输入文件的 Authenticode 内容类型不匹配。')

    # Authenticode's messageDigest covers the inner SEQUENCE value, excluding its DER header.
    inner = content['content'].parsed
    if not isinstance(inner, core.Sequence):
        raise ValueError('无效的 Authenticode 内容。')
    if expected_oid == SPC_INDIRECT_DATA:
        file_digest = algos.DigestInfo.load(inner[1].dump(), strict=True)
        if file_digest['digest_algorithm']['algorithm'].native != 'sha256':
            raise ValueError('当前签名钥匙仅支持 SHA-256，请检查安装包指定的摘要算法。')
    attributes = cms.CMSAttributes([
        {'type': 'content_type', 'values': [expected_oid]},
        {'type': 'message_digest', 'values': [sha256(inner.contents).digest()]},
    ])
    return envelope, attributes
