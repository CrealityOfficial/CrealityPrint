"""Count every local material group using the exact physical-contact traversal."""
from hierarchy.component_contacts import HERE, HELPERS, function_text

CONTACT_HELPERS = ('checked_token', 'resolve', 'valid_key', 'source_cell')


def shader_source():
    source = (HERE / 'block_source.cs').read_text(encoding='utf-8')
    contacts = (HERE / 'component_contacts.cs').read_text(encoding='utf-8')
    body = (HERE / 'complete_group_census.cs').read_text(encoding='utf-8')
    body = body.replace('// SHARED_BLOCK_SOURCE_HELPERS',
                        '\n'.join(function_text(source, name) for name in HELPERS))
    body = body.replace('// SHARED_CONTACT_VALIDATION',
                        '\n'.join(function_text(contacts, name) for name in CONTACT_HELPERS))
    return body.replace('// SHARED_PHYSICAL_CONTACTS', function_text(contacts, 'physical_contacts'))
