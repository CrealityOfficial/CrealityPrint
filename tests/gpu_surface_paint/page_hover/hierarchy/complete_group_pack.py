"""V3 packer assembled from exact production contact and source helpers."""
from hierarchy.component_contacts import HERE, HELPERS, function_text
from hierarchy.complete_group_census import CONTACT_HELPERS


def shader_source():
    source = (HERE / 'block_source.cs').read_text(encoding='utf-8')
    contacts = (HERE / 'component_contacts.cs').read_text(encoding='utf-8')
    body = (HERE / 'complete_group_pack.cs').read_text(encoding='utf-8')
    body = body.replace('// SHARED_BLOCK_SOURCE_HELPERS',
                        '\n'.join(function_text(source, name) for name in HELPERS))
    body = body.replace('// SHARED_CONTACT_VALIDATION',
                        '\n'.join(function_text(contacts, name) for name in CONTACT_HELPERS))
    return body.replace('// SHARED_PHYSICAL_CONTACTS', function_text(contacts, 'physical_contacts'))
