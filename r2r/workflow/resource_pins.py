"""Bridge to the existing ResourceSpec/ResourceManager API, supplied by the application."""
import hashlib
from .contracts import canonical
from .adapters import CapabilityFailed


class ResourceCatalog:
    def __init__(self, manager, specs, *, metadata_only=False):
        self.metadata_only = metadata_only
        self.manager = manager
        self.specs = {}
        for spec in specs:
            key = (spec.id, spec.version)
            if key in self.specs:
                raise ValueError('duplicate resource id/version')
            self.specs[key] = spec

    def validate(self, pins):
        for pin in pins.values():
            if (pin['resource'], pin['version']) not in self.specs:
                raise ValueError('resource version is not registered: ' + pin['resource'])

    def pin(self, resource_id, version):
        """Application authoring helper; acquire once to obtain a resolver-verified pin."""
        spec = self.specs[(resource_id, version)]
        if self.metadata_only:
            fingerprint = self.manager.inspect(spec)['fingerprint']
        else:
            with self.manager.acquire(spec) as lease:
                fingerprint = lease.fingerprint
        return {'resource': resource_id, 'version': version, 'fingerprint': fingerprint,
                'spec_digest': hashlib.sha256(canonical(spec.to_dict()).encode()).hexdigest()}

    def acquire(self, pins):
        """Runs in the controller's executor; cleanup partial loads on any error."""
        leases, facts = {}, {}
        try:
            self.validate(pins)
            for alias, pin in sorted(pins.items()):
                spec = self.specs[(pin['resource'], pin['version'])]
                digest = hashlib.sha256(canonical(spec.to_dict()).encode()).hexdigest()
                if 'spec_digest' in pin and pin['spec_digest'] != digest:
                    raise CapabilityFailed('resource descriptor differs from pinned definition')
                if self.metadata_only:
                    metadata = self.manager.inspect(spec)
                    lease = MetadataLease(metadata)
                else:
                    lease = self.manager.acquire(spec)
                leases[alias] = lease
                if lease.fingerprint != pin['fingerprint']:
                    raise CapabilityFailed('resource content differs from pinned fingerprint')
                facts[alias] = {'resource': spec.id, 'version': spec.version,
                                'fingerprint': lease.fingerprint, 'spec_digest': digest, 'cache_key': lease.key}
            return leases, facts
        except BaseException:
            for lease in leases.values():
                try:
                    lease.close()
                except Exception:
                    pass  # Continue releasing the remaining pins; preserve the load failure.
            raise


class MetadataLease:
    """Coordinator pin: actual loader-owned values stay in their Worker process."""
    def __init__(self, metadata):
        self.fingerprint = metadata['fingerprint']
        self.key = metadata['cache_key']
        self.value = None

    def close(self):
        pass
