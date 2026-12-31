"""Translate the build-time OS and RAM selection to EDK2 definitions."""
from dataclasses import dataclass
import os


@dataclass(frozen=True)
class BootProfile:
    system: str
    ram: int

    def __post_init__(self):
        if self.system not in ("linux", "macos") or self.ram not in (8, 12):
            raise ValueError("Select TB710FU_OS=linux|macos and TB710FU_RAM_GIB=8|12")

    @classmethod
    def configured(cls):
        return cls(os.environ.get("TB710FU_OS", "linux"), int(os.environ.get("TB710FU_RAM_GIB", "8")))

    @property
    def definitions(self):
        return {"TB710FU_MACOS": "1" if self.system == "macos" else "0",
                "TB710FU_RAM_GIB": str(self.ram)}

    @property
    def names(self):
        if self.system == "macos":
            return "tb710fuMacPkg", "Tb710fuMacMenu"
        return "tb710fuPkg", "Tb710fuMenu"


if __name__ == "__main__":
    try:
        profile = BootProfile.configured()
    except ValueError as error:
        raise SystemExit(str(error))
    print(profile.system, *profile.definitions.values(), *profile.names)
