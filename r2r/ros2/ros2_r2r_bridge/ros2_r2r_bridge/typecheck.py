"""Check on startup: whether the type in the R2R registry corresponds to the type structure of the same name installed by the ROS (RIHS01)

Humble does not provide type Hash when running, so read from the ament share directory the ROS installed .msg, with the same set of R2R
Algorithms compare with Hashi. Different structures (e.g. Jazzy’s sensor_msgs/Range varance) cannot be straight bytes.
Maps directly reject instead of allowing the opposite to decipher the wrong data.
"""

import os


def ros_type_hash(type_name, share_dir_of):
    """share_dir_of(pkg) -> This ROS package contains a share directory. Returns (hash, err)."""
    from r2r.msg.registry import TypeRegistry

    reg = TypeRegistry()
    loaded, todo = set(), [type_name]
    while todo:
        full = todo.pop()
        pkg = full.split("/")[0]
        if pkg not in loaded:
            loaded.add(pkg)
            try:
                d = os.path.join(share_dir_of(pkg), "msg")
            except Exception as e:  # Noqa: BLE001 - PackageNotFoundError etc.
                return None, "ROS 侧找不到包 %s（%s）" % (pkg, e)
            reg.add_package_dir(pkg, d)
        if full not in reg:
            return None, "ROS 侧没有类型 %s" % full
        todo.extend(n for n in reg.get(full).nested_types() if n.split("/")[0] not in loaded or n not in reg)
    try:
        return reg.type_hash(type_name), ""
    except Exception as e:  # noqa: BLE001
        return None, "ROS 侧 %s 无法计算哈希: %s" % (type_name, e)


def check_type(type_name, r2r_registry, share_dir_of):
    """returns (ok,detail)"""
    if type_name not in r2r_registry:
        return False, "R2R 侧没有类型 %s（自定义类型请加进 msg_path）" % type_name
    r2r_hash = r2r_registry.type_hash(type_name)
    ros_hash, err = ros_type_hash(type_name, share_dir_of)
    if ros_hash is None:
        return False, err
    if ros_hash != r2r_hash:
        return False, "%s 两侧结构不同（R2R %s… / ROS %s…），不能桥接" % (type_name, r2r_hash[7:19], ros_hash[7:19])
    return True, r2r_hash
